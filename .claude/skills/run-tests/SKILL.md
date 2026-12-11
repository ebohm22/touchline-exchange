---
name: run-tests
description: Configure, build, and run the my-exchange Catch2 test suite. Use whenever verifying the matching engine or the Phase 2/3 server — after writing a test, after changing code, or to confirm the suite is green. Knows the Debug, ASan/UBSan, and ThreadSanitizer presets, the unit_tests/server_tests split, and how to run a single test case.
---

# Run the matching-engine test suite

The canonical inner loop for this repo. Always run from the repo root.
CMake is at `/opt/homebrew/bin/cmake`; if `cmake` is not found, prefix `PATH`:
`export PATH="/opt/homebrew/bin:$PATH"`.

## Standard run (Debug)

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

`ctest --preset debug` already sets `--output-on-failure`.

## Sanitized run (Address + UndefinedBehavior)

Run this before declaring any engine change done. The matching engine's most
likely bug class is iterator/reference invalidation in the book, which a plain
Debug build will happily pass while ASan catches it.

```sh
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
```

## `unit_tests` vs. `server_tests`

`tests/CMakeLists.txt` builds **two** executables (`ctest` runs both together):

- **`unit_tests`** — Phase 1's engine tests plus everything in
  `server_core` (`ThreadSafeQueue`, `OrderIdAllocator`, `OutboundSink`,
  `SymbolEngineActor`, `OrderRouter`, `MarketDataPublisher`). No Asio/JSON —
  fast, dependency-light.
- **`server_tests`** — everything touching `server_net`/`server_marketdata`
  (the protocol codec, the symbol-registry loader, `ConnectionHandler`,
  `ExchangeServer`, the market-data wire codec, `MarketDataConnection`,
  `MarketDataServer`). Needs Asio, Boost, and nlohmann/json.

Both are registered with CTest, so `ctest --preset <preset>` runs the full
suite regardless of which executable a test lives in.

## ThreadSanitizer run (`tsan` preset)

Phase 2 introduced real shared-memory concurrency (one thread per symbol);
Phase 3 added a second, independent io-thread pool for market data.
**ASan/UBSan do not catch data races** — only TSan does, and it must run
*alone* (mutually exclusive with `EXCHANGE_SANITIZE`, enforced by a
`FATAL_ERROR` in the root `CMakeLists.txt`). Run this as a mandatory gate for
any change touching `ThreadSafeQueue`, `SymbolEngineActor`, `OrderRouter`,
`ConnectionHandler`, `ExchangeServer`, `MarketDataPublisher`,
`MarketDataConnection`, or `MarketDataServer`:

```sh
cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan
```

TSan runs are noticeably slower (~10-20x) than Debug — expect low tens of
seconds for the full suite, not milliseconds.

A clean `tsan` run links a small suppression (`src/server/tsan_suppressions.cpp`)
for one confirmed-benign upstream Asio false positive
(`asio::detail::conditionally_enabled_mutex`, see `docs/DECISIONS.md` D34) —
if TSan ever reports something new, check the reported type/function against
that suppression's scope before assuming it's the same known issue.

## Run one test case while iterating

Catch2 lets you filter by test name or `[tag]`:

```sh
./build/debug/tests/unit_tests "time priority within a price level"
./build/debug/tests/unit_tests "[cancel]"
./build/debug/tests/unit_tests --list-tests

./build/debug/tests/server_tests "[symbol-engine-actor]"
./build/debug/tests/server_tests "[connection-handler]"
./build/debug/tests/server_tests --list-tests
```

A single `ctest --timeout <seconds>` (or per-test `--timeout`) is worth adding
when iterating on anything network/thread-related — a hung test otherwise
blocks the whole run indefinitely instead of failing fast.

## Interpreting results

- **All green** → the feature is proven. Record metrics in `docs/DECISIONS.md`
  if this closed out a decision (see the `record-decision` skill).
- **Red** → read the Catch2 diff (`REQUIRE( a == b )` prints both sides). Fix the
  engine, not the test, unless the test itself encodes a wrong expectation — in
  which case fix the test and note why in the commit.
- **Build error under `-Werror`** → the engine target is strict
  (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion`). Fix the code; do not
  silence the warning without a documented reason.
