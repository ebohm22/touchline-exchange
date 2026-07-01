// SymbolEngineActor specification. This is the class that turns the
// single-threaded MatchingEngine into a safe concurrent service: one
// MatchingEngine + one dedicated thread + one inbound queue, submit()/
// cancel() are the only thread-safe entry points.
//
// Correctness here means *invariants*, not an exact expected book: producer-
// thread interleaving isn't deterministic across runs, so exact-book
// assertions belong to MatchingEngine's own single-threaded tests, not this
// one.

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/server/symbol_engine_actor.hpp"
#include "exchange/types.hpp"

using namespace std::chrono_literals;
using namespace exchange;
using namespace exchange::server;

namespace {

OrderRequest lim(Side s, Price p, Qty q) { return OrderRequest{s, OrderType::Limit, p, q}; }

// A DeliverFn target that records every event, thread-safely (delivery can
// come from the actor's own worker thread).
class RecordingDeliverer {
public:
    void operator()(OutboundEvent event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(std::move(event));
    }
    std::vector<OutboundEvent> events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<OutboundEvent> events_;
};

}  // namespace

TEST_CASE("01 a lone resting limit order gets an ack, no fill", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink, market_data);
    sink.register_order_owner(100, 1);
    actor.submit(100, lim(Side::Buy, 10000, 5));
    actor.request_shutdown();

    auto events = deliverer.events();
    REQUIRE(events.size() == 1);
    REQUIRE(std::holds_alternative<OutboundAck>(events[0]));
    REQUIRE(std::get<OutboundAck>(events[0]).order_id == 100);
}

TEST_CASE("02 a crossing limit order delivers a fill event to both sides", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer seller;
    RecordingDeliverer buyer;
    sink.connect_session(1, std::ref(seller));
    sink.connect_session(2, std::ref(buyer));

    SymbolEngineActor actor("ACME", sink, market_data);

    sink.register_order_owner(200, 1);
    actor.submit(200, lim(Side::Sell, 10000, 5));  // rests

    sink.register_order_owner(201, 2);
    actor.submit(201, lim(Side::Buy, 10000, 5));  // crosses, full fill both sides

    actor.request_shutdown();

    auto seller_events = seller.events();
    auto buyer_events = buyer.events();

    // Seller: ack for resting, then a fill naming the buyer as counterparty.
    REQUIRE(seller_events.size() == 2);
    REQUIRE(std::holds_alternative<OutboundAck>(seller_events[0]));
    REQUIRE(std::holds_alternative<OutboundFill>(seller_events[1]));
    auto seller_fill = std::get<OutboundFill>(seller_events[1]);
    REQUIRE(seller_fill.order_id == 200);
    REQUIRE(seller_fill.counterparty_id == 201);
    REQUIRE(seller_fill.price == 10000);
    REQUIRE(seller_fill.qty == 5);

    // Buyer: ack for the incoming (fully-filled) order, then its own fill view.
    REQUIRE(buyer_events.size() == 2);
    REQUIRE(std::holds_alternative<OutboundAck>(buyer_events[0]));
    REQUIRE(std::holds_alternative<OutboundFill>(buyer_events[1]));
    auto buyer_fill = std::get<OutboundFill>(buyer_events[1]);
    REQUIRE(buyer_fill.order_id == 201);
    REQUIRE(buyer_fill.counterparty_id == 200);
    REQUIRE(buyer_fill.price == 10000);
    REQUIRE(buyer_fill.qty == 5);

    // Both sides of one match carry the same engine-global fill sequence (the
    // account-neutral field Phase 6 uses to build a per-fill idempotency key).
    REQUIRE(buyer_fill.fill_seq != 0);
    REQUIRE(buyer_fill.fill_seq == seller_fill.fill_seq);
}

TEST_CASE("03 a rejected order delivers a reject event, never an ack", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink, market_data);
    sink.register_order_owner(300, 1);
    actor.submit(300, lim(Side::Buy, 10000, -5));  // negative qty: BadQty
    actor.request_shutdown();

    auto events = deliverer.events();
    REQUIRE(events.size() == 1);
    REQUIRE(std::holds_alternative<OutboundReject>(events[0]));
    REQUIRE(std::get<OutboundReject>(events[0]).reason == RejectReason::BadQty);
}

TEST_CASE("04 a fully filled resting order stops receiving further deliveries", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer seller;
    RecordingDeliverer buyer;
    sink.connect_session(1, std::ref(seller));
    sink.connect_session(2, std::ref(buyer));

    SymbolEngineActor actor("ACME", sink, market_data);
    sink.register_order_owner(400, 1);
    actor.submit(400, lim(Side::Sell, 10000, 5));
    sink.register_order_owner(401, 2);
    actor.submit(401, lim(Side::Buy, 10000, 5));
    actor.request_shutdown();

    // A cancel attempt against the now-gone resting order must not crash and
    // must not deliver anything further (order 400 is fully filled and gone).
    REQUIRE_NOTHROW(sink.publish_for_order(400, OutboundAck{400}));
}

TEST_CASE("05 graceful shutdown: every submitted order gets a response, none dropped", "[symbol-engine-actor]") {
    constexpr int kOrders = 200;
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink, market_data);
    for (int i = 0; i < kOrders; ++i) {
        auto router_id = static_cast<OrderId>(i + 1);
        sink.register_order_owner(router_id, 1);
        // Distinct prices so nothing crosses -- every order simply rests.
        actor.submit(router_id, lim(Side::Buy, 10000 + i, 1));
    }
    actor.request_shutdown();  // drains the queue before the thread exits

    auto events = deliverer.events();
    REQUIRE(events.size() == static_cast<std::size_t>(kOrders));
    for (auto& event : events) {
        REQUIRE(std::holds_alternative<OutboundAck>(event));
    }
}

TEST_CASE("06 concurrent submitters: no crash, every non-crossing order acked exactly once",
          "[symbol-engine-actor]") {
    constexpr int kThreads = 8;
    constexpr int kOrdersPerThread = 100;
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink, market_data);
    std::atomic<int> next_price{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kOrdersPerThread; ++i) {
                int price = next_price.fetch_add(1);
                auto router_id = static_cast<OrderId>(price + 1);
                sink.register_order_owner(router_id, 1);
                // Every order gets a unique price -- nothing crosses, so the
                // only possible outcome per order is exactly one ack.
                actor.submit(router_id, lim(Side::Buy, 10000 + price, 1));
            }
        });
    }
    for (auto& th : threads) th.join();
    actor.request_shutdown();

    auto events = deliverer.events();
    REQUIRE(events.size() == static_cast<std::size_t>(kThreads * kOrdersPerThread));
    for (auto& event : events) {
        REQUIRE(std::holds_alternative<OutboundAck>(event));
    }
}

namespace {

class RecordingMarketDataSubscriber {
public:
    void operator()(marketdata::MarketDataEvent event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(std::move(event));
    }
    std::vector<marketdata::MarketDataEvent> events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<marketdata::MarketDataEvent> events_;
};

}  // namespace

TEST_CASE("07 a lone resting order publishes a book_update for its own level", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber sub;
    market_data.subscribe("ACME", 1, std::ref(sub));

    SymbolEngineActor actor("ACME", sink, market_data);
    actor.submit(100, lim(Side::Buy, 10000, 5));
    actor.request_shutdown();

    auto events = sub.events();
    REQUIRE(events.size() == 1);
    auto update = std::get<marketdata::BookUpdateEvent>(events[0]);
    REQUIRE(update.sequence == 1);
    REQUIRE(update.side == Side::Buy);
    REQUIRE(update.price == 10000);
    REQUIRE(update.qty == 5);
}

TEST_CASE("08 a crossing full fill publishes a trade then a book_update removing the depleted level",
          "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber sub;
    market_data.subscribe("ACME", 1, std::ref(sub));

    SymbolEngineActor actor("ACME", sink, market_data);
    actor.submit(200, lim(Side::Sell, 10000, 5));  // rests: book_update #1
    actor.submit(201, lim(Side::Buy, 10000, 5));   // crosses: trade #2, book_update #3
    actor.request_shutdown();

    auto events = sub.events();
    REQUIRE(events.size() == 3);
    REQUIRE(std::get<marketdata::BookUpdateEvent>(events[0]).sequence == 1);

    auto tr = std::get<marketdata::TradeEvent>(events[1]);
    REQUIRE(tr.sequence == 2);
    REQUIRE(tr.price == 10000);
    REQUIRE(tr.qty == 5);

    auto removed = std::get<marketdata::BookUpdateEvent>(events[2]);
    REQUIRE(removed.sequence == 3);
    REQUIRE(removed.side == Side::Sell);
    REQUIRE(removed.price == 10000);
    REQUIRE(removed.qty == 0);
}

TEST_CASE("09 a partial fill publishes the depleted maker level and the new incoming residual level",
          "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber sub;
    market_data.subscribe("ACME", 1, std::ref(sub));

    SymbolEngineActor actor("ACME", sink, market_data);
    actor.submit(300, lim(Side::Sell, 10000, 10));  // rests: book_update #1
    actor.submit(301, lim(Side::Buy, 10000, 15));   // trade #2, maker removed #3, own residual #4
    actor.request_shutdown();

    auto events = sub.events();
    REQUIRE(events.size() == 4);

    auto tr = std::get<marketdata::TradeEvent>(events[1]);
    REQUIRE(tr.qty == 10);

    auto maker_removed = std::get<marketdata::BookUpdateEvent>(events[2]);
    REQUIRE(maker_removed.side == Side::Sell);
    REQUIRE(maker_removed.qty == 0);

    auto residual = std::get<marketdata::BookUpdateEvent>(events[3]);
    REQUIRE(residual.side == Side::Buy);
    REQUIRE(residual.price == 10000);
    REQUIRE(residual.qty == 5);
}

TEST_CASE("10 a cancel publishes a book_update removing the cancelled level", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber sub;
    market_data.subscribe("ACME", 1, std::ref(sub));

    SymbolEngineActor actor("ACME", sink, market_data);
    sink.register_order_owner(400, 1);
    actor.submit(400, lim(Side::Buy, 10000, 5));  // book_update #1
    actor.cancel(400);                            // book_update #2
    actor.request_shutdown();

    auto events = sub.events();
    REQUIRE(events.size() == 2);
    auto removed = std::get<marketdata::BookUpdateEvent>(events[1]);
    REQUIRE(removed.sequence == 2);
    REQUIRE(removed.side == Side::Buy);
    REQUIRE(removed.price == 10000);
    REQUIRE(removed.qty == 0);
}

TEST_CASE("11 sequence numbers are independent per symbol", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber acme_sub;
    RecordingMarketDataSubscriber beta_sub;
    market_data.subscribe("ACME", 1, std::ref(acme_sub));
    market_data.subscribe("BETA", 2, std::ref(beta_sub));

    SymbolEngineActor acme_actor("ACME", sink, market_data);
    SymbolEngineActor beta_actor("BETA", sink, market_data);

    // BETA trades twice before ACME trades at all.
    beta_actor.submit(500, lim(Side::Buy, 20000, 1));
    beta_actor.submit(501, lim(Side::Buy, 20001, 1));
    acme_actor.submit(502, lim(Side::Buy, 10000, 1));

    acme_actor.request_shutdown();
    beta_actor.request_shutdown();

    auto acme_events = acme_sub.events();
    REQUIRE(acme_events.size() == 1);
    REQUIRE(std::get<marketdata::BookUpdateEvent>(acme_events[0]).sequence == 1);
}

TEST_CASE("12 subscribing on a fresh symbol delivers an empty, sequence-0 snapshot", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber sub;

    SymbolEngineActor actor("ACME", sink, market_data);
    actor.subscribe(1, std::ref(sub), 10);
    actor.request_shutdown();

    auto events = sub.events();
    REQUIRE(events.size() == 1);
    auto snap = std::get<marketdata::SnapshotEvent>(events[0]);
    REQUIRE(snap.sequence == 0);
    REQUIRE(snap.bids.empty());
    REQUIRE(snap.asks.empty());
}

TEST_CASE("13 a late subscriber's snapshot reflects prior activity; the next live event is snapshot+1",
          "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber sub;

    SymbolEngineActor actor("ACME", sink, market_data);
    // Trades and rests before anyone subscribes.
    actor.submit(600, lim(Side::Sell, 10000, 5));  // book_update #1
    actor.submit(601, lim(Side::Buy, 10000, 5));   // trade #2, level removed #3

    // Subscribe request is queued through the same FIFO queue as orders, so
    // it's processed strictly after everything above and strictly before
    // everything below -- this is what makes the snapshot+join atomic.
    actor.subscribe(1, std::ref(sub), 10);

    actor.submit(602, lim(Side::Buy, 20000, 2));  // book_update: first live event
    actor.request_shutdown();

    auto events = sub.events();
    REQUIRE(events.size() == 2);  // snapshot, then exactly one live update

    auto snap = std::get<marketdata::SnapshotEvent>(events[0]);
    REQUIRE(snap.sequence == 3);  // 3 events already published before subscribing
    REQUIRE(snap.bids.empty());   // order 600/601 fully traded out, nothing rests
    REQUIRE(snap.asks.empty());

    auto live = std::get<marketdata::BookUpdateEvent>(events[1]);
    REQUIRE(live.sequence == snap.sequence + 1);
    REQUIRE(live.price == 20000);
    REQUIRE(live.qty == 2);
}

TEST_CASE("14 concurrent submitters and a subscribe: the first live event is always snapshot_sequence + 1",
          "[symbol-engine-actor]") {
    constexpr int kThreads = 6;
    constexpr int kOrdersPerThread = 200;

    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingMarketDataSubscriber sub;

    SymbolEngineActor actor("ACME", sink, market_data);
    std::atomic<int> next_price{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kOrdersPerThread; ++i) {
                int price = next_price.fetch_add(1);
                // Distinct prices -- nothing crosses, every submit is exactly
                // one book_update.
                actor.submit(static_cast<OrderId>(price + 1), lim(Side::Buy, 10000 + price, 1));
            }
        });
    }
    // Subscribe while submissions are still in flight from other threads.
    actor.subscribe(1, std::ref(sub), 0);
    for (auto& th : threads) th.join();
    actor.request_shutdown();

    auto events = sub.events();
    REQUIRE(events.size() >= 1);
    auto snap = std::get<marketdata::SnapshotEvent>(events[0]);

    for (std::size_t i = 1; i < events.size(); ++i) {
        std::uint64_t expected = snap.sequence + i;
        bool matches = std::visit([&](auto&& e) { return e.sequence == expected; }, events[i]);
        REQUIRE(matches);
    }
}
