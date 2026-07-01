// OrderIdAllocator specification. This is the global, router-owned id
// source: one atomic counter shared across all symbols, so ids are unique
// system-wide, independent of each MatchingEngine's own per-engine id
// counter.

#include <set>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/order_id_allocator.hpp"
#include "exchange/types.hpp"

using namespace exchange;
using namespace exchange::server;

TEST_CASE("01 successive next() calls are strictly increasing", "[order-id-allocator]") {
    OrderIdAllocator alloc;
    OrderId a = alloc.next();
    OrderId b = alloc.next();
    OrderId c = alloc.next();

    REQUIRE(a < b);
    REQUIRE(b < c);
}

TEST_CASE("02 next() never returns NO_ORDER_ID", "[order-id-allocator]") {
    OrderIdAllocator alloc;
    REQUIRE(alloc.next() != NO_ORDER_ID);
}

TEST_CASE("03 concurrent next() calls produce N*M unique ids", "[order-id-allocator]") {
    constexpr int kThreads = 8;
    constexpr int kCallsPerThread = 1000;

    OrderIdAllocator alloc;
    std::vector<std::vector<OrderId>> results(kThreads);

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            results[static_cast<std::size_t>(t)].reserve(static_cast<std::size_t>(kCallsPerThread));
            for (int i = 0; i < kCallsPerThread; ++i) {
                results[static_cast<std::size_t>(t)].push_back(alloc.next());
            }
        });
    }
    for (auto& th : threads) th.join();

    std::set<OrderId> unique;
    for (auto& v : results) {
        for (auto id : v) unique.insert(id);
    }
    REQUIRE(unique.size() == static_cast<std::size_t>(kThreads * kCallsPerThread));
}
