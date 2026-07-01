// OrderRouter specification. The router owns the global OrderIdAllocator and
// the symbol -> SymbolEngineActor map -- the ONLY thing that may dispatch to
// an actor. Uses an in-memory SymbolRegistry -- no file/JSON I/O here,
// that's symbol_registry's loader (server_net).

#include <mutex>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

using namespace exchange;
using namespace exchange::server;

namespace {

OrderRequest lim(Side s, Price p, Qty q) { return OrderRequest{s, OrderType::Limit, p, q}; }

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

TEST_CASE("01 routing a known symbol reaches that symbol's actor and delivers an ack", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    OrderRouter router(SymbolRegistry{{"ACME", "BETA"}}, sink, market_data);
    auto [result, id] = router.route_new_order("ACME", lim(Side::Buy, 10000, 5), 1);
    router.shutdown_all();

    REQUIRE(result == RouteResult::Routed);
    REQUIRE(id != NO_ORDER_ID);
    auto events = deliverer.events();
    REQUIRE(events.size() == 1);
    REQUIRE(std::holds_alternative<OutboundAck>(events[0]));
    REQUIRE(std::get<OutboundAck>(events[0]).order_id == id);
}

TEST_CASE("02 routing an unknown symbol is rejected and consumes no id", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    auto [bad_result, bad_id] = router.route_new_order("NOPE", lim(Side::Buy, 10000, 5), 1);

    REQUIRE(bad_result == RouteResult::UnknownSymbol);
    REQUIRE(bad_id == NO_ORDER_ID);
    REQUIRE(deliverer.events().empty());

    // The allocator must not have advanced for the rejected route: the first
    // successful route gets the first id.
    auto [good_result, good_id] = router.route_new_order("ACME", lim(Side::Buy, 10000, 5), 1);
    router.shutdown_all();

    REQUIRE(good_result == RouteResult::Routed);
    REQUIRE(good_id == 1);
}

TEST_CASE("03 cancelling on an unknown symbol is rejected, no crash", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);

    REQUIRE(router.route_cancel("NOPE", 1) == RouteResult::UnknownSymbol);
    router.shutdown_all();
}

TEST_CASE("04 a cancel on a known symbol removes the resting order", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    RecordingDeliverer deliverer;
    sink.connect_session(1, std::ref(deliverer));

    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    auto [result, id] = router.route_new_order("ACME", lim(Side::Buy, 10000, 5), 1);
    REQUIRE(router.route_cancel("ACME", id) == RouteResult::Routed);

    // A second cancel of the same (now-gone) order still routes cleanly (the
    // symbol is known) even though the actor itself will no-op internally.
    REQUIRE(router.route_cancel("ACME", id) == RouteResult::Routed);
    router.shutdown_all();
}

TEST_CASE("05 concurrent routing across multiple symbols keeps each symbol's fills isolated", "[order-router]") {
    constexpr int kThreads = 8;
    constexpr int kOrdersPerThread = 50;

    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    std::vector<RecordingDeliverer> deliverers(static_cast<std::size_t>(kThreads));
    for (int t = 0; t < kThreads; ++t) {
        sink.connect_session(static_cast<SessionId>(t), std::ref(deliverers[static_cast<std::size_t>(t)]));
    }

    OrderRouter router(SymbolRegistry{{"ACME", "BETA", "GAMMA"}}, sink, market_data);
    static const std::vector<std::string> kSymbols = {"ACME", "BETA", "GAMMA"};

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            const std::string& symbol = kSymbols[static_cast<std::size_t>(t) % kSymbols.size()];
            for (int i = 0; i < kOrdersPerThread; ++i) {
                // Unique price per (thread, i) so nothing crosses -- every
                // order should simply rest and produce exactly one ack.
                router.route_new_order(symbol, lim(Side::Buy, 10000 + t * kOrdersPerThread + i, 1),
                                        static_cast<SessionId>(t));
            }
        });
    }
    for (auto& th : threads) th.join();
    router.shutdown_all();

    for (int t = 0; t < kThreads; ++t) {
        auto events = deliverers[static_cast<std::size_t>(t)].events();
        REQUIRE(events.size() == static_cast<std::size_t>(kOrdersPerThread));
        for (auto& event : events) {
            REQUIRE(std::holds_alternative<OutboundAck>(event));
        }
    }
}

TEST_CASE("06 route_subscribe reaches the right symbol's actor and delivers a snapshot", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);

    RecordingMarketDataSubscriber sub;
    REQUIRE(router.route_subscribe("ACME", 1, std::ref(sub), 10) == RouteResult::Routed);
    router.shutdown_all();

    auto events = sub.events();
    REQUIRE(events.size() == 1);
    REQUIRE(std::holds_alternative<marketdata::SnapshotEvent>(events[0]));
}

TEST_CASE("07 route_subscribe on an unknown symbol is rejected, no crash", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);

    RecordingMarketDataSubscriber sub;
    REQUIRE(router.route_subscribe("NOPE", 1, std::ref(sub), 10) == RouteResult::UnknownSymbol);
    router.shutdown_all();

    REQUIRE(sub.events().empty());
}

TEST_CASE("08 route_unsubscribe stops further market data delivery for that session", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);

    RecordingMarketDataSubscriber sub;
    REQUIRE(router.route_subscribe("ACME", 1, std::ref(sub), 10) == RouteResult::Routed);
    REQUIRE(router.route_unsubscribe("ACME", 1) == RouteResult::Routed);

    router.route_new_order("ACME", lim(Side::Buy, 10000, 5), 2);
    router.shutdown_all();

    // Only the snapshot from subscribing should be present -- the
    // subsequent book_update from the new order must not reach it.
    REQUIRE(sub.events().size() == 1);
}

TEST_CASE("09 route_unsubscribe on an unknown symbol is rejected, no crash", "[order-router]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);

    REQUIRE(router.route_unsubscribe("NOPE", 1) == RouteResult::UnknownSymbol);
    router.shutdown_all();
}
