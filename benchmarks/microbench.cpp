// Microbenchmark A (pure matching engine, no networking, no threads): the
// ceiling of the core algorithm in isolation. Input is the recorded replay
// session, so runs are directly comparable across optimization attempts.

#include <cstdint>
#include <vector>

#include <benchmark/benchmark.h>

#include "exchange/matching_engine.hpp"
#include "replay.hpp"
#include "session.hpp"

namespace {

// Loaded once. Prefer the recorded file (the checked-in artifact); fall back to
// generating the same deterministic sequence in-process if it's missing.
const std::vector<bench::Action>& session() {
    static const std::vector<bench::Action> s = [] {
        try {
            return bench::read_session(BENCH_SESSION_FILE);
        } catch (...) {
            return bench::generate_session(0xC0FFEEULL, 200'000);
        }
    }();
    return s;
}

// The headline number: sustained single-threaded throughput of submit_order +
// cancel_order over a realistic mixed flow. A fresh engine per iteration keeps
// the book from growing unbounded across iterations and makes each iteration
// identical work.
void BM_ReplaySession(benchmark::State& state) {
    const auto& actions = session();
    std::uint64_t submits = 0;
    for (auto _ : state) {
        exchange::MatchingEngine engine;
        bench::ReplayStats st = bench::replay(engine, actions);
        submits = st.submits;
        benchmark::DoNotOptimize(st.checksum);
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations() * submits));
}
BENCHMARK(BM_ReplaySession)->Unit(benchmark::kMillisecond);

// Steady-state rest + cancel: submit a passive limit at a fresh price, then
// cancel it, so the book size is constant across iterations. Isolates the
// insert/index/erase cost (map node + list node + id_index churn) from the
// match loop, to help attribute where time goes.
void BM_RestThenCancel(benchmark::State& state) {
    exchange::MatchingEngine engine;
    // A little standing depth so the map isn't trivially small.
    for (int i = 0; i < 500; ++i) {
        engine.submit_order(exchange::OrderRequest{exchange::Side::Buy, exchange::OrderType::Limit, 1000 + i, 10});
    }
    exchange::Price px = 100'000;
    for (auto _ : state) {
        auto r = engine.submit_order(
            exchange::OrderRequest{exchange::Side::Sell, exchange::OrderType::Limit, px, 10});
        benchmark::DoNotOptimize(r.id);
        bool ok = engine.cancel_order(r.id);
        benchmark::DoNotOptimize(ok);
        if (++px > 200'000) px = 100'000;
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_RestThenCancel);

// Match-heavy: a deep resting book on one side, swept by marketable orders.
// Rebuilds the depth inside the timed region only when it runs low, so the
// steady state is "cross one price level and pop it," isolating the match loop.
void BM_MatchAgainstDepth(benchmark::State& state) {
    using namespace exchange;
    MatchingEngine engine;
    auto build_depth = [&engine] {
        for (int i = 0; i < 2000; ++i) {
            engine.submit_order(OrderRequest{Side::Sell, OrderType::Limit, 100'000 + i, 5});
        }
    };
    build_depth();
    int remaining = 2000;
    std::uint64_t traded = 0;
    for (auto _ : state) {
        if (remaining <= 1) {
            state.PauseTiming();
            build_depth();
            remaining = 2000;
            state.ResumeTiming();
        }
        // Marketable buy that lifts (at least) the best ask level.
        auto r = engine.submit_order(OrderRequest{Side::Buy, OrderType::Market, 0, 5});
        traded += r.fills.size();
        benchmark::DoNotOptimize(r);
        --remaining;
    }
    benchmark::DoNotOptimize(traded);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_MatchAgainstDepth);

}  // namespace

BENCHMARK_MAIN();
