// MarketDataPublisher specification. Per-symbol pub/sub registry: any
// SymbolEngineActor may publish(), any number of sessions may subscribe per
// symbol. publish() must stay fast and must never deadlock even if a
// subscriber's own delivery callback calls back into the publisher (e.g. to
// unsubscribe itself on overflow) -- that reentrancy is exercised directly
// below, not just assumed safe.

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/marketdata/market_data_publisher.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::marketdata;

namespace {

TradeEvent trade(std::string symbol, std::uint64_t seq, Price price, Qty qty) {
    return TradeEvent{std::move(symbol), seq, price, qty};
}

class RecordingSubscriber {
public:
    void operator()(MarketDataEvent event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(std::move(event));
    }
    std::vector<MarketDataEvent> events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<MarketDataEvent> events_;
};

}  // namespace

TEST_CASE("01 a subscriber receives a published event for its symbol", "[market-data-publisher]") {
    MarketDataPublisher publisher;
    RecordingSubscriber sub;
    publisher.subscribe("ACME", 1, std::ref(sub));

    publisher.publish("ACME", trade("ACME", 1, 10000, 5));

    auto events = sub.events();
    REQUIRE(events.size() == 1);
    REQUIRE(std::get<TradeEvent>(events[0]).qty == 5);
}

TEST_CASE("02 publishing to a symbol with no subscribers does not crash", "[market-data-publisher]") {
    MarketDataPublisher publisher;
    REQUIRE_NOTHROW(publisher.publish("ACME", trade("ACME", 1, 10000, 5)));
}

TEST_CASE("03 two subscribers to the same symbol both receive the same event", "[market-data-publisher]") {
    MarketDataPublisher publisher;
    RecordingSubscriber sub1;
    RecordingSubscriber sub2;
    publisher.subscribe("ACME", 1, std::ref(sub1));
    publisher.subscribe("ACME", 2, std::ref(sub2));

    publisher.publish("ACME", trade("ACME", 1, 10000, 5));

    REQUIRE(sub1.events().size() == 1);
    REQUIRE(sub2.events().size() == 1);
}

TEST_CASE("04 a subscriber to symbol A receives nothing when symbol B publishes", "[market-data-publisher]") {
    MarketDataPublisher publisher;
    RecordingSubscriber sub;
    publisher.subscribe("A", 1, std::ref(sub));

    publisher.publish("B", trade("B", 1, 10000, 5));

    REQUIRE(sub.events().empty());
}

TEST_CASE("05 unsubscribe stops further delivery to that session", "[market-data-publisher]") {
    MarketDataPublisher publisher;
    RecordingSubscriber sub;
    publisher.subscribe("ACME", 1, std::ref(sub));
    publisher.unsubscribe("ACME", 1);

    publisher.publish("ACME", trade("ACME", 1, 10000, 5));

    REQUIRE(sub.events().empty());
}

TEST_CASE("06 unsubscribe_all removes a session from every symbol it subscribed to", "[market-data-publisher]") {
    MarketDataPublisher publisher;
    RecordingSubscriber sub;
    publisher.subscribe("A", 1, std::ref(sub));
    publisher.subscribe("B", 1, std::ref(sub));
    publisher.unsubscribe_all(1);

    publisher.publish("A", trade("A", 1, 10000, 5));
    publisher.publish("B", trade("B", 1, 20000, 5));

    REQUIRE(sub.events().empty());
}

TEST_CASE("07 a delivery callback may re-enter the publisher (e.g. to unsubscribe) without deadlocking",
          "[market-data-publisher]") {
    MarketDataPublisher publisher;
    std::atomic<int> delivered{0};

    publisher.subscribe("ACME", 1, [&](MarketDataEvent) {
        delivered.fetch_add(1);
        publisher.unsubscribe("ACME", 1);
    });

    publisher.publish("ACME", trade("ACME", 1, 10000, 5));
    // A second publish must not reach the now-unsubscribed session.
    publisher.publish("ACME", trade("ACME", 2, 10000, 5));

    REQUIRE(delivered.load() == 1);
}

TEST_CASE("08 concurrent publish from multiple threads delivers to every subscriber, no crash",
          "[market-data-publisher]") {
    constexpr int kPublishers = 8;
    constexpr int kEventsPerPublisher = 200;

    MarketDataPublisher publisher;
    RecordingSubscriber sub;
    publisher.subscribe("ACME", 1, std::ref(sub));

    std::vector<std::thread> threads;
    for (int t = 0; t < kPublishers; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kEventsPerPublisher; ++i) {
                publisher.publish("ACME", trade("ACME", 1, 10000, 1));
            }
        });
    }
    for (auto& th : threads) th.join();

    REQUIRE(sub.events().size() == static_cast<std::size_t>(kPublishers * kEventsPerPublisher));
}
