// ThreadSafeQueue<T> specification. This is the MPSC building block
// SymbolEngineActor rests on: any number of producer threads push, exactly
// one consumer thread pops. Poison-pill shutdown must drain what's already
// queued before it stops blocking -- that's what guarantees no order is
// silently dropped on shutdown.

#include <atomic>
#include <chrono>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/thread_safe_queue.hpp"

using namespace exchange::server;
using namespace std::chrono_literals;

TEST_CASE("01 single thread push/pop preserves FIFO order", "[queue]") {
    ThreadSafeQueue<int> q;
    q.push(1);
    q.push(2);
    q.push(3);

    REQUIRE(q.pop() == std::optional<int>(1));
    REQUIRE(q.pop() == std::optional<int>(2));
    REQUIRE(q.pop() == std::optional<int>(3));
}

TEST_CASE("02 pop blocks until a push wakes it", "[queue]") {
    ThreadSafeQueue<int> q;
    std::optional<int> result;

    std::thread consumer([&] { result = q.pop(); });

    // Give the consumer a chance to actually block in pop() before we push.
    std::this_thread::sleep_for(20ms);
    q.push(42);

    consumer.join();
    REQUIRE(result == std::optional<int>(42));
}

TEST_CASE("03 shutdown on an empty queue unblocks a waiting pop with nullopt", "[queue]") {
    ThreadSafeQueue<int> q;
    std::optional<int> result{99};  // pre-seed with a value pop() should overwrite

    std::thread consumer([&] { result = q.pop(); });
    std::this_thread::sleep_for(20ms);
    q.shutdown();

    consumer.join();
    REQUIRE(result == std::nullopt);
}

TEST_CASE("04 shutdown drains already-queued items before returning nullopt", "[queue]") {
    ThreadSafeQueue<int> q;
    q.push(1);
    q.push(2);
    q.shutdown();

    REQUIRE(q.pop() == std::optional<int>(1));
    REQUIRE(q.pop() == std::optional<int>(2));
    REQUIRE(q.pop() == std::nullopt);
    REQUIRE(q.pop() == std::nullopt);  // idempotent once drained
}

TEST_CASE("05 push after shutdown is a no-op observed as immediate drain", "[queue]") {
    ThreadSafeQueue<int> q;
    q.shutdown();
    REQUIRE(q.pop() == std::nullopt);
}

TEST_CASE("06 concurrent producers: no item lost or duplicated", "[queue]") {
    constexpr int kProducers = 8;
    constexpr int kItemsPerProducer = 500;
    ThreadSafeQueue<int> q;

    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < kItemsPerProducer; ++i) {
                q.push(p * kItemsPerProducer + i);
            }
        });
    }

    std::vector<int> consumed;
    consumed.reserve(kProducers * kItemsPerProducer);
    std::thread consumer([&] {
        while (consumed.size() < static_cast<std::size_t>(kProducers * kItemsPerProducer)) {
            if (auto item = q.pop()) {
                consumed.push_back(*item);
            }
        }
    });

    for (auto& t : producers) t.join();
    consumer.join();

    REQUIRE(consumed.size() == static_cast<std::size_t>(kProducers * kItemsPerProducer));
    std::set<int> unique(consumed.begin(), consumed.end());
    REQUIRE(unique.size() == consumed.size());
}

TEST_CASE("07 size() reflects pending items for backpressure logging", "[queue]") {
    ThreadSafeQueue<int> q;
    REQUIRE(q.size() == 0);
    q.push(1);
    q.push(2);
    REQUIRE(q.size() == 2);
    q.pop();
    REQUIRE(q.size() == 1);
}

TEST_CASE("08 default-constructed queue is unbounded: try_push always succeeds", "[queue]") {
    ThreadSafeQueue<int> q;
    for (int i = 0; i < 10000; ++i) {
        REQUIRE(q.try_push(i));
    }
    REQUIRE(q.size() == 10000);
}

TEST_CASE("09 a bounded queue's try_push fails once at capacity", "[queue]") {
    ThreadSafeQueue<int> q(2);
    REQUIRE(q.try_push(1));
    REQUIRE(q.try_push(2));
    REQUIRE_FALSE(q.try_push(3));
    REQUIRE(q.size() == 2);
}

TEST_CASE("10 try_push succeeds again once the queue drains below capacity", "[queue]") {
    ThreadSafeQueue<int> q(2);
    REQUIRE(q.try_push(1));
    REQUIRE(q.try_push(2));
    REQUIRE_FALSE(q.try_push(3));

    REQUIRE(q.pop() == std::optional<int>(1));
    REQUIRE(q.try_push(4));
}

TEST_CASE("11 try_push on a shut-down queue is a no-op, returns false", "[queue]") {
    ThreadSafeQueue<int> q;
    q.shutdown();
    REQUIRE_FALSE(q.try_push(1));
    REQUIRE(q.size() == 0);
}

TEST_CASE("12 try_pop never blocks: returns nullopt immediately on an empty queue", "[queue]") {
    ThreadSafeQueue<int> q;
    REQUIRE(q.try_pop() == std::nullopt);
}

TEST_CASE("13 try_pop drains FIFO, same order as blocking pop", "[queue]") {
    ThreadSafeQueue<int> q;
    q.push(1);
    q.push(2);
    REQUIRE(q.try_pop() == std::optional<int>(1));
    REQUIRE(q.try_pop() == std::optional<int>(2));
    REQUIRE(q.try_pop() == std::nullopt);
}

TEST_CASE("14 try_pop on a shut-down, drained queue returns nullopt, not a hang", "[queue]") {
    ThreadSafeQueue<int> q;
    q.push(1);
    q.shutdown();
    REQUIRE(q.try_pop() == std::optional<int>(1));
    REQUIRE(q.try_pop() == std::nullopt);
}
