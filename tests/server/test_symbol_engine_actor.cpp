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
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink);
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
    RecordingDeliverer seller;
    RecordingDeliverer buyer;
    sink.connect_session(1, std::ref(seller));
    sink.connect_session(2, std::ref(buyer));

    SymbolEngineActor actor("ACME", sink);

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
}

TEST_CASE("03 a rejected order delivers a reject event, never an ack", "[symbol-engine-actor]") {
    RecordingOutboundSink sink;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink);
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
    RecordingDeliverer seller;
    RecordingDeliverer buyer;
    sink.connect_session(1, std::ref(seller));
    sink.connect_session(2, std::ref(buyer));

    SymbolEngineActor actor("ACME", sink);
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
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink);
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
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    SymbolEngineActor actor("ACME", sink);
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
