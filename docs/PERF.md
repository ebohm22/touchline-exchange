# Phase 5 — Performance measurement & optimization log

Measured-fast, not guessed-fast. Every optimization below is justified by a
profiling/benchmark number taken *before* the change, and kept only after the
full test suite plus ASan and TSan stayed green.

## Environment

- Apple M5, 10 cores, macOS (arm64), Apple clang 21, `-O3` (Release).
- No `perf` on macOS; profiling via the built-in `sample` sampling profiler.
- Harness: `benchmarks/` (Google Benchmark microbench + a real TCP `load_client`),
  replaying a deterministic recorded session (`benchmarks/data/session.orders`,
  200k actions: ~184k submits, ~16k cancels, ~22k market orders + marketable
  limits).

## Concrete target (set before optimizing)

- **Pure matching latency (T2−T1): sub-millisecond p99** under realistic load.
- **Microbench (engine, single-threaded): ≥ tens of thousands of orders/sec.**

Deliberately modest vs. a real exchange (single-digit µs) — the goal is the
discipline, on a general-purpose laptop/OS, not competing with HFT hardware.

## Baselines

Microbenchmark (pure engine, no networking), median of repetitions:

| Benchmark            | Time/op | Throughput      |
|----------------------|---------|-----------------|
| `BM_ReplaySession`   | ~77 ns/order | **12.9 M orders/s** |
| `BM_RestThenCancel`  | ~55 ns  | 18.2 M/s        |
| `BM_MatchAgainstDepth` | ~62 ns | 16.1 M/s        |

End-to-end over TCP (closed loop, one order outstanding), fresh empty book:

| Metric      | Baseline (logging on, the shipped default) |
|-------------|--------------------------------------------|
| throughput  | ~9.4 k orders/s |
| p50         | ~96 µs |
| p99         | ~304 µs |
| p999        | ~472 µs |
| max         | ~3.9 ms |

**Immediate finding:** the target is already met by a wide margin *before any
optimization* — the engine matches at ~77 ns/order (p99 matching ≪ 1 ms) and
sustains ~400× the "tens of thousands/sec" bar. So the engine's data structures
are almost certainly *not* where end-to-end time goes. Matching is ~0.08 µs of a
~96 µs round trip: **< 0.1 %**.

## Profiling: where the server actually spends time

`sample` on the server under load, before optimizing (leaf-frame counts):

| Frame                         | Samples |
|-------------------------------|---------|
| `log_event`                   | 161 |
| `__write_nocancel` (stderr write) | 149 |
| `MatchingEngine::submit_order`| 9 |
| `get_book_snapshot`           | 0 |

The server's active CPU is dominated by **synchronous `std::cerr` writes from
per-order lifecycle logging** — one locked `write` syscall per received/acked
event, and one *per fill*. The matching itself is a rounding error. This is the
textbook "the bottleneck is a logging call" result, found by measurement.

## Optimization #1 — per-order logging becomes opt-in (kept)

- **Change (one thing):** `log_event` returns immediately unless `EXCHANGE_LOG`
  is set (read once). The default hot path is now a single predicted branch — no
  lock, no formatting, no syscall. Logging is observational only (nothing reads
  it back), so this is purely a verbosity default, not a behavior change.
- **Correctness:** full suite **160/160 green under `debug`, `asan`, and `tsan`**.
- **Result** (controlled A/B, fresh empty book each side; then 3 repeats of the
  kept build):

  | Metric     | Before (log on) | After (log off) | Δ |
  |------------|-----------------|-----------------|---|
  | throughput | 9.4 k/s | **11.2–11.5 k/s** | **+20 %** |
  | p50        | 96 µs | **~85 µs** | −11 % |
  | p99        | 304 µs | **~272 µs** | −11 % |
  | p999       | 472 µs | ~430 µs | −9 % |
  | max        | 3.9 ms | ~2.0 ms | −48 % |

  Repeatable across three fresh runs (11.2/11.3/11.5 k/s; p50 79–85 µs) — not
  one-off noise.
- **Re-profiled after:** `log_event` and `__write_nocancel` drop to **0**
  samples. Remaining active time is `read` (network round-trip wait) plus
  `pthread` sync and `malloc`/`free` from the inherent cross-thread handoff and
  JSON serialization — i.e. the irreducible networked-round-trip cost, not our
  data structures.

## Candidates evaluated and NOT pursued (measure-first discipline)

- **Flat array-indexed order book** (the plan's "most likely single biggest
  win"): **declined.** The engine is 77 ns/order (12.9 M/s) and appears in ~8–9
  of ~160 active server samples — matching is < 0.1 % of end-to-end latency. A
  flat book keyed by tick offset needs real bounds/resize handling (prices span
  `[1, 1e12]`) and carries correctness risk, to optimize a cost three orders of
  magnitude below the round trip. Not justified. `std::map` at a few hundred
  levels is ~log₂(200) ≈ 8 comparisons — cheap, and never the hotspot.
- **`Order` struct layout / packing:** declined — same reason; the engine is not
  the bottleneck, so 3.2 forbids touching it without a number pointing there.
- **Lock-free `ThreadSafeQueue`:** declined. The profile shows `pthread` time,
  but this workload has one producer and one consumer per symbol — the queue
  mutex is *uncontended*; the cost is the cross-thread *wakeup* (`cond_signal` /
  `mutexwait`), which a lock-free structure does not remove. No contention →
  no justification (this was the "only if profiling shows contention" gate).
- **`publish()` / `get_book_snapshot` in the publish path:** declined for the
  realistic case — **0 samples** with a normal bounded book and a couple of
  subscribers. (A separate observation: replaying the session repeatedly against
  one long-lived server leaves net resting orders, growing the book unbounded
  and making the O(book) `level_qty_at` full-snapshot slow — but that is a test
  artifact of an unbalanced replay, not a realistic steady state. The fix is
  bounding the test, not the code. A good example of resisting an optimization
  that intuition flagged but the realistic profile did not confirm.)

## Instrumentation choice (per-stage breakdown)

Rather than add invasive T0–T3 timestamps to the very hot path being measured
(which would perturb it), the breakdown is derived from: **T2−T1** = the
microbench (77 ns), **total round trip** = the client-side `load_client`
timestamps (~85 µs), and the **profiler** attributing the gap to network wait +
handoff + serialization. The client-side round-trip timing is the sanctioned
lighter-weight option.

## Where this stopped, and why

The concrete target was met before optimizing (engine) and the one server-side
bottleneck the profiler identified (logging) is fixed and verified. The
remaining ~85 µs is dominated by the TCP round trip and the inherent
io-thread → actor-queue → strand → io-thread handoff; further micro-optimization
of our code cannot meaningfully move a network-round-trip-bound closed-loop
latency at proportionate effort. Kernel-bypass networking, a lock-free queue,
and custom allocators are understood but deliberately out of scope. Stopped
after one measured, verified win plus a set of data-backed declines.
