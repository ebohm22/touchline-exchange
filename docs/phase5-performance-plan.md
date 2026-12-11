# Phase 5 Build Plan — Performance Measurement & Optimization

**Scope:** Take the correctness-first system built in Phases 1–4 and make it fast — but *measured*-fast, not guessed-fast. This phase is fundamentally different in character from the previous four: there's no new feature or subsystem being built. The deliverable is a benchmarking harness, a set of measurements, and a small number of targeted optimizations justified by those measurements — plus the discipline of proving each optimization didn't break correctness.

**Definition of done:** You have reproducible throughput and latency numbers for the order → match → fill pipeline, you've identified the actual bottleneck(s) via profiling rather than intuition, you've made one or more targeted changes that measurably improve those numbers, and your full test suite — including ASan/TSan runs — still passes after every change.

**Dependency:** This phase assumes Phases 1–3 are functionally complete and correctness-tested (Phase 4's UI isn't on the performance-critical path and isn't a focus here — see 4.1). It also assumes you've already got ASan/TSan wired into your build, from the earlier discussion — this phase leans on that constantly, since "faster but now has a data race" is not a successful outcome.

---

## 1. Research Phase

### 1.1 The core discipline to understand before touching any code: measure first, optimize second, measure again

This is worth internalizing as a mindset before it's a technique. The single most common failure mode in performance work — at any experience level — is optimizing something that was never actually the bottleneck, based on intuition about what "should" be slow. Real systems are full of counterintuitive bottlenecks (a logging call, a string allocation, a cache-unfriendly struct layout) that only profiling reveals. Everything in this phase's research and design sections exists in service of this discipline; resist the urge to skip to "let's just replace `std::map`" before you have a number proving it matters.

### 1.2 Benchmarking concepts to understand
- **Throughput vs. latency**, as genuinely different (sometimes conflicting) things to measure. Throughput = orders processed per second under sustained load. Latency = time for one order to travel through the pipeline. A system can have high throughput and bad tail latency (most orders are fast, but 1% take 50x as long) — this is common and important, which is why the next point matters.
- **Percentiles, especially tail latency (p99, p999).** Averages hide the bad cases. A matching engine with a 10μs average but a 50ms p99 has a real problem an average would completely conceal — a single slow trade is exactly what a real trading counterparty would notice and complain about. Get comfortable thinking in p50/p95/p99/p999 rather than "average," permanently, for this kind of system.
- **Microbenchmarking pitfalls** — the compiler optimizing away work it can prove is unused (dead code elimination stripping your benchmark's "work" entirely if the result is never consumed), and benchmarking a single operation in isolation vs. under realistic contention/load. Google Benchmark (Phase 1's research already flagged this library) has established idioms (`benchmark::DoNotOptimize`) for avoiding the first pitfall — learn these before trusting any benchmark number.

### 1.3 Profiling concepts to understand
- **Sampling profilers** (`perf` on Linux, or Instruments on macOS) — periodically sample the call stack while your program runs under real load, and build a picture of where time is actually spent, as a flame graph or similar. This is how you find *actual* hotspots rather than guessed ones.
- **Cache behavior basics** — cache lines, false sharing (two threads modifying different variables that happen to share a cache line, causing invisible contention), and why data layout (an array of structs vs. a struct of arrays, packing hot fields together) can matter more than algorithmic complexity at this scale. You don't need to become a cache expert, but you need enough to interpret what `perf` tells you when it points at cache misses.
- **Lock contention profiling** — distinct from CPU profiling; you want to know not just "where is CPU time spent" but "where are threads *waiting*." `perf` can show this too (via lock/futex tracing), and it directly follows up on the Phase 2 concurrency design (were your mutex-protected queues actually a bottleneck, or fine as-is?).

### 1.4 Explicitly out of scope for this research pass
Don't research kernel bypass networking (DPDK/Solarflare), FPGA acceleration, or custom memory allocators as things you'll *build* — these are genuinely how real exchanges shave nanoseconds, but they're disproportionate engineering investment for a personal project's marginal benefit, and pulling them in risks turning a learning project into an infrastructure yak-shave. It's fine — good, even — to *understand conceptually* that these exist and why (worth a paragraph of reading), without spending implementation time on them. Note them in Section 4.3 as "known techniques deliberately not pursued," not as a checklist item.

---

## 2. Design Phase

### 2.1 What to measure, and where to instrument

Instrument three points in the pipeline with timestamps, so you can compute both end-to-end latency and per-stage breakdown:

```
T0: order received by connection handler (network read complete)
T1: order dequeued by SymbolEngineActor, about to call MatchingEngine::submit_order()
T2: MatchingEngine::submit_order() returns (matching complete)
T3: Fill event(s) published (MarketDataPublisher::publish() called)
```

From these: `T1-T0` is queueing delay (network → engine handoff), `T2-T1` is pure matching engine time (Phase 1's hot path), `T3-T2` is publish dispatch time. This breakdown matters because "the system is slow" is not actionable — "queueing delay is fine but matching time has a bad tail" is.

```cpp
struct LatencyTrace {
    OrderId order_id;
    std::chrono::steady_clock::time_point t0_received;
    std::chrono::steady_clock::time_point t1_dequeued;
    std::chrono::steady_clock::time_point t2_matched;
    std::chrono::steady_clock::time_point t3_published;
};
```

Use `steady_clock`, not `system_clock` — you want monotonic duration measurement, not wall-clock time, and `steady_clock` is immune to NTP adjustments messing with your numbers mid-benchmark.

### 2.2 The benchmarking harness

Two distinct kinds of benchmark, because they answer different questions:

**A. Microbenchmark — pure matching engine, no networking, no threads (Google Benchmark, in-process)**

Directly exercises `MatchingEngine::submit_order()` in a tight loop with realistic synthetic order flow — this isolates Phase 1's core algorithm from every later phase's overhead, and is your baseline for "how fast can the core loop possibly be."

```cpp
static void BM_SubmitOrder(benchmark::State& state) {
    MatchingEngine engine;
    // pre-populate book with resting orders for realistic depth
    for (auto _ : state) {
        auto order = generate_synthetic_order();  // varied price/side/qty
        auto fills = engine.submit_order(order);
        benchmark::DoNotOptimize(fills);
    }
}
BENCHMARK(BM_SubmitOrder);
```

**B. End-to-end load test — real client(s) over real network, against the running server**

A separate load-generating client process that opens real TCP/WebSocket connections and fires orders at realistic (and then unrealistically high, to find the ceiling) rates, recording the `LatencyTrace` data via the server's own instrumentation (2.1) or by timestamping request→ack round-trip from the client side. This measures the *actual* system you built, including Phase 2's queueing and Phase 3's publish path, not just the algorithmic core.

You need both — A tells you the ceiling of your algorithm in isolation; B tells you what you're actually delivering end-to-end, and the gap between them tells you how much overhead the networking/concurrency layers are adding.

### 2.3 Reproducible load generation

Use the audit/event log you built in Phase 1 (the `Fill`/order event stream, originally added for replay capability per Phase 1's design) as a source of **replayable, realistic order flow** — record a session's worth of orders (from your market-maker bot plus manual trading) once, then replay that exact sequence as your benchmark's input every time. This gives you apples-to-apples comparisons across optimization attempts: same input, different code, comparable output — rather than each benchmark run being against randomized synthetic data that makes before/after comparisons noisy and unreliable.

### 2.4 The optimize-measure-verify loop

For every candidate optimization, follow the same sequence, no exceptions:

1. Run the benchmark suite (2.2A and/or 2.2B), record baseline numbers
2. Make **one** targeted change
3. Re-run the full correctness test suite (Phase 1–3's tests) — including ASan and TSan — and confirm it's still green
4. Re-run the benchmark, compare against the baseline from step 1
5. Keep the change only if it measurably helped *and* correctness held; otherwise revert

The discipline of one change at a time is what makes the "did this actually help" question answerable — batching several optimizations together and seeing an improvement tells you the batch helped, not which part of it did, which makes the exercise far less educational.

### 2.5 Candidate optimizations to evaluate (not a commitment to implement all of them)

In rough order of "likely to matter, based on where systems like this typically bottleneck" — but treat this as a hypothesis list to test via 2.4, not a to-do list to blindly execute:

- **Order book structure**: replace `std::map<Price, std::deque<Order>>` with a flatter, array-indexed structure keyed by tick offset from a reference price — turns O(log n) price-level lookup into O(1), at the cost of more complex bounds/resize handling. This is the most likely single biggest win, since it directly attacks Phase 1's known complexity tradeoff (flagged back in the Phase 1 plan, Section 2.2, as "the first optimization once benchmarked").
- **`Order` struct layout**: reordering fields for better packing/alignment, and checking whether the struct fits cleanly into cache lines given how it's accessed in the hot loop.
- **Allocation reduction**: are you allocating (e.g. via `std::deque` node churn, or `std::vector<Fill>` reallocating per order) inside the matching hot path? Pre-reserving capacity or switching to a pool allocator for `Order`/`Fill` objects is a common, well-understood win — but only worth doing if profiling (1.3) actually shows allocation as a hotspot.
- **Queue implementation** (Phase 2's mutex-protected `ThreadSafeQueue`): only revisit this if lock contention profiling (1.3) actually shows meaningful time spent waiting on it. This was explicitly deferred in the Phase 2 plan pending real measurement — this is that measurement moment.
- **`publish()` dispatch cost** (Phase 3): only relevant if you have a realistically large number of subscribers; at personal-project subscriber counts this is unlikely to show up as a hotspot at all, and is worth confirming that rather than assuming.

---

## 3. System-Defining Decisions

### 3.1 Define a concrete performance target before optimizing — and make it proportionate

Decide, in writing, what "fast enough" means *for this project's purposes* before you start — otherwise optimization has no natural stopping point and can consume unbounded time for diminishing, and largely irrelevant, returns. **Recommendation:** something like "sub-millisecond p99 for `T2-T1` (pure matching latency) under a realistic replayed load, and the microbenchmark (2.2A) sustaining at least tens of thousands of orders/sec single-threaded." These numbers are dramatically slower than real exchanges (which target single-digit microseconds) — and that's fine and expected. The goal here is to *practice the discipline* of measuring and targeted optimization, not to compete with production HFT infrastructure on a personal laptop with a general-purpose OS scheduler, non-realtime kernel, and no specialized hardware.

### 3.2 Profile before guessing, every time — codified as a rule, not just a mindset

Restated from 1.1 as an explicit rule because it's the thing most likely to be skipped under momentum: no change from the candidate list (2.5) gets implemented without a profiling result (1.3) or benchmark result (2.2) pointing at it first. If you're ever about to write "let's just optimize X" without a number backing it, stop and profile instead.

### 3.3 Optimizations must not regress correctness — sanitizers are part of the definition of "done," not optional

Every optimization pass in the loop (2.4) requires a green sanitizer run, not just a green normal test run. This matters more here than in earlier phases specifically because performance optimization is exactly the kind of work that tempts you into subtly unsafe shortcuts (raw pointers instead of smart pointers "for speed," relaxed atomics, hand-rolled lock-free structures) — the categories of bug ASan/TSan exist to catch. A faster system with a new data race is a regression, not progress, even though the benchmark number improved.

### 3.4 The event log becomes your load-generation source of truth

Formalized from 2.3: standardize on recorded-session replay as your primary benchmarking input, rather than freshly randomized synthetic orders for every run. This is what makes your before/after comparisons trustworthy — and it's a nice payoff for a design decision (the event log) you made all the way back in Phase 1 for an entirely different reason (audit trail), which is a good illustration of why that kind of forward-looking design discipline paid off.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **Phase 4's UI is explicitly out of scope for optimization work.** It's not on any performance-critical path (matching, order entry, market data) — spending this phase's effort there would be misdirected relative to the project's actual learning goals.
- **No implementation of kernel bypass, FPGA, or custom allocators** (per 1.4) — understand them conceptually, don't build them. If, after exhausting the candidate list in 2.5, you're still hungry for more and specifically want to explore one of these as its own dedicated learning project, that's a great idea — just recognize it as a *new* project, not a continuation of this phase's proportionate scope.
- **Every optimization must survive the full test suite plus ASan/TSan** (3.3) before being kept.

### 4.2 Soft constraints worth respecting anyway
- Keep a written log of each optimization attempt — what you changed, what the benchmark showed before/after, whether you kept it — even informally. This is genuinely useful later (both as a personal record of what you learned, and practically, in case a "reverted" idea turns out to matter once something else changes upstream of it).
- Don't chase an optimization whose benchmark improvement is within noise (run any promising result at least 2-3 times before trusting it — benchmark variance on a general-purpose dev machine, especially with other processes running, is real and easy to mistake for a genuine effect).

### 4.3 Known techniques deliberately not pursued (for context, not action)
Worth understanding conceptually, explicitly not part of this phase's implementation scope: kernel bypass networking (DPDK, Solarflare/OpenOnload), FPGA-based matching/risk checks, colocation and physical latency, and lock-free (as opposed to merely well-profiled mutex-based) data structures unless 2.5's queue investigation specifically justifies one. These represent where real exchange infrastructure goes *beyond* what general-purpose software and hardware can achieve — genuinely interesting to read about, disproportionate to build here.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- **Google Benchmark** (flagged back in Phase 1's research as the tool for this) — now actually integrated via CMake, with a dedicated benchmark target separate from your test targets.
- **`perf`** (Linux) or equivalent — typically already available or a single package-manager install away; no code dependency, just a system tool you run against your compiled binary.
- A **release/optimized build configuration** distinct from your debug and sanitizer builds — benchmarking a `-O0` debug build produces meaningless numbers. Add a proper `-O2` (or `-O3`, benchmark both) CMake configuration if you don't already have one.

### 5.2 Expected resource footprint
- **This phase consumes more of *your* time than machine resources** — profiling runs and benchmark iterations are quick individually; the cost is in careful iteration (2.4's loop) and interpretation, not raw compute.
- **Benchmark run time**: microbenchmarks (2.2A) complete in seconds; end-to-end load tests (2.2B) might run for tens of seconds to a couple minutes per run to get stable percentile data — budget for running these repeatedly, not once.
- **No new persistent resource costs** — this phase doesn't add memory or CPU footprint to the *running system*; if anything, successful optimizations reduce it.

### 5.3 Effort/time budget
- Research (Section 1): a day or so — profiling tools specifically (`perf` and reading flame graphs) have a real learning curve if this is your first time; budget accordingly, it's worth doing properly since it's a broadly transferable skill well beyond this project
- Design (Section 2): half a day — mostly instrumentation placement (2.1) and getting the benchmarking harness (2.2) actually working correctly (including avoiding the compiler-optimizes-away-my-benchmark trap from 1.2) before trusting any number it produces
- Implementation/iteration: this is genuinely open-ended, which is why 3.1's concrete target matters — without a defined stopping point, this phase can expand indefinitely. Budget a fixed number of optimization attempts (e.g. "I'll pursue the top 2-3 items from 2.5's list, then stop and reassess") rather than treating "make it faster" as an unbounded goal

---

## 6. Success Criteria for Phase 5

You're done when:
1. You have a working, reproducible benchmarking harness (both microbenchmark and end-to-end) with recorded baseline numbers, using replayed real order flow (3.4) rather than one-off synthetic data
2. You can point to profiling output (not intuition) as the justification for every optimization you actually implemented
3. At least one optimization produced a measured, repeated (not one-off-noise) improvement in either throughput or tail latency
4. The full correctness test suite, including ASan and TSan runs, is green after every kept optimization
5. You've hit or consciously revised the concrete target you set in 3.1 — and can articulate why you stopped where you did, rather than optimization trailing off without a clear endpoint
6. You can explain, for at least one candidate from 2.5 that you *decided not to pursue*, why the profiling data didn't justify it — proving the measure-first discipline actually shaped your decisions, not just your narrative after the fact
