# my-exchange

A from-scratch exchange, built in phases. **Phase 1** is a single-threaded,
in-memory, single-symbol **core matching engine** — a library, not a service.
No threads, no networking, no persistence, no UI.

> Definition of done for Phase 1: feed the engine a sequence of orders
> programmatically and get back correct trades, correct resting-book state, and
> correct partial fills — proven by an automated test suite, not by eyeballing.

## Layout

```
include/exchange/   Public headers — the engine's contract
src/                Engine implementation
tests/              Catch2 test suite (written before the implementation)
bench/              (later) micro-benchmarks for the Phase 5 baseline
cmake/              (reserved) build helpers
```

## Build & test

Requires CMake ≥ 3.20 and a C++20 compiler. Catch2 v3 is fetched automatically.

```sh
# Configure + build + test (Debug)
cmake --preset debug
cmake --build --preset debug
ctest --preset debug

# Same, with Address + UB sanitizers (recommended while developing the engine)
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
```

Or without presets:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

## Design notes

- Price and quantity are integers everywhere (ticks) — never floating point.
- The public interface (`submit_order` / `cancel_order` / `get_book_snapshot`) is
  the only way to touch the book; internals are fully private.
- One `MatchingEngine` instance handles exactly one symbol and knows nothing about
  threads, networking, or the wall clock.
