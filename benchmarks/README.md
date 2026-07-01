# Benchmarks

Performance measurement for the matching engine and the networked server. Built
only under the `bench` preset (Release, optimization on) — benchmarking a Debug
or sanitizer build produces meaningless numbers.

```sh
cmake --preset bench
cmake --build --preset bench -j
```

## What's here

| Target           | What it measures |
|------------------|------------------|
| `microbench`     | Google Benchmark of the pure `MatchingEngine` (no networking, no threads) — the ceiling of the core algorithm. |
| `load_client`    | End-to-end request→ack latency + throughput against a running server over real TCP. |
| `record_session` | Writes the deterministic replay session to a file. |
| `replay_driver`  | A framework-free replay loop, for a sampling profiler to attach to. |

## Reproducible input

Both the microbench and the load client replay the **same recorded session** so
before/after comparisons are apples-to-apples rather than fresh random noise
every run. The session is generated deterministically (fixed seed) by
`record_session` and written to `benchmarks/data/session.orders` (git-ignored;
regenerate any time — it's identical). If the file is absent, the tools fall
back to generating the same sequence in-process.

```sh
./build/bench/benchmarks/record_session benchmarks/data/session.orders
```

The session is a realistic single-symbol flow: passive limits building depth
near a drifting mid, marketable orders that cross and generate trades, and
periodic cancels.

## Running the microbenchmark

```sh
./build/bench/benchmarks/microbench --benchmark_repetitions=3 \
    --benchmark_report_aggregates_only=true
```

- `BM_ReplaySession` — sustained single-threaded throughput over the mixed flow
  (the headline "orders/sec" number).
- `BM_RestThenCancel` / `BM_MatchAgainstDepth` — isolate the rest/cancel path and
  the match loop to help attribute where time goes.

## Running the end-to-end load test

Start the server, then fire the session at it. `EXCHANGE_LOG` is unset, so the
server's per-order lifecycle logging stays off (it is a synchronous stderr write
per event and dominates the server's active CPU when on — measured, see the perf
notes):

```sh
./build/bench/exchange_server_main &        # order entry on TCP 9000
./build/bench/benchmarks/load_client 127.0.0.1 9000 ALPHA
```

The client reports throughput and p50/p90/p99/p999/max round-trip latency
(closed loop, one order outstanding). Compare against the microbench: the gap is
the networking + concurrency overhead, not the algorithm.

## Profiling

There is no `perf` on macOS; use the built-in sampling profiler against the
framework-free driver or the running server:

```sh
./build/bench/benchmarks/replay_driver 500 &   # engine-only
sample $! 5 -file /tmp/engine.txt

./build/bench/exchange_server_main &           # whole server, under load
sample $(pgrep -f exchange_server_main) 6 -file /tmp/server.txt
```
