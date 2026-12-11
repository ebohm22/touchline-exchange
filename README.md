# my-exchange

A stock exchange built from scratch in C++20: a price-time-priority matching
engine, networked order entry, a live market-data feed, and on top of it a
fantasy-football market where you buy and sell shares in Premier League clubs
against a fleet of trading bots. Clubs pay dividends based on their real match
results.

![Season observer: leaderboard and every club's price over a simulated season](docs/images/season-observer.png)

## At a glance

| | |
|---|---|
| Matching engine | ~77 ns per order, **12.9 M orders/s** on one core (Apple M5, `-O3`) |
| End to end over TCP | ~85 µs p50 / ~272 µs p99 round trip, closed loop |
| Tests | **396** Catch2 cases, run under AddressSanitizer/UBSan and ThreadSanitizer as well as plain Debug |
| Determinism | the same seed replays a full simulated season byte for byte |
| Design record | 87 numbered decisions with the alternatives considered, in [docs/DECISIONS.md](docs/DECISIONS.md) |
| Size | ~16k lines of C++ plus ~10k lines of tests; a no-build HTML/JS front end |

The latency numbers and how they were measured are in [docs/PERF.md](docs/PERF.md).

## What's inside

The system was built in 13 phases, each layer a client of the one below it.
The matching engine has not changed since phase 1.

1. **Matching engine.** A single-symbol limit order book with integer prices,
   price-time priority, partial fills and O(1) cancel. It is a library with no
   threads, I/O or clock.
2. **Order entry.** One actor thread per symbol behind an `OrderRouter`, reached
   over TCP (newline-delimited JSON) or a WebSocket gateway for browsers.
3. **Market data.** A WebSocket feed of snapshots plus increments. Each
   subscriber has a bounded queue, and a subscriber that falls behind is
   disconnected rather than allowed to stall the publisher.
4. **Web UI.** A live depth ladder, trade tape and order form in plain
   HTML/JS.
5. **Performance.** A benchmark harness and a sampling profiler. One
   optimisation was kept, and the rejected ones are listed with the numbers
   that ruled them out.
6. **Brokerage.** Accounts, a double-entry custody ledger, IPOs of 20 club
   symbols, gameweek dividends, relegation and promotion, and SQLite
   persistence.
7. **Season simulator.** A synthetic league plus bots of seven strategy types,
   all trading through the real gateway. A full 38-gameweek season runs in
   seconds.
8. **Observer.** A recording of every event in the season, and a dashboard
   that can scrub back to any moment of it.
9. **Market maker.** A two-sided liquidity provider with inventory skew, a
   kill switch and position limits.
10. **Short selling and margin.** Mark-to-market margin, forced liquidation
    and a defined insolvency state.
11. **Market balance.** A closed economy in which a transaction fee funds the
    dividend pool, plus metrics that test whether prices follow on-pitch
    performance.
12. **Calibration.** The underwriter and the market maker split into
    separate accounts, with float sized against the capital available.
13. **Play mode.** Sign up, get £2,000, trade against the bots, and advance
    the season one gameweek at a time.

```mermaid
flowchart LR
  subgraph clients [Clients]
    direction TB
    tcp["Scripts<br/>TCP, JSON lines"]
    web["Browser"]
    bots["Bots · market maker<br/>· liquidator"]
  end
  tcp --> oe["TCP order entry"]
  web --> gw["WebSocket gateway<br/>auth · validation<br/>share reservation"]
  bots --> gw
  oe --> router["OrderRouter"]
  gw --> router
  router --> actors["One actor thread<br/>per symbol, each owning<br/>a MatchingEngine"]
  actors --> md["Market-data feed<br/>WebSocket snapshot<br/>+ increments"]
  gw <--> ledger["Custody ledger<br/>cash · positions<br/>margin · dividends"]
  sim["Season simulator"] -. runs .-> bots
  sim --> rec["Season recording"] --> obs["Observer feed<br/>and dashboard"]
```

## Design notes worth reading

Each entry is in [docs/DECISIONS.md](docs/DECISIONS.md) under its number.

- **Logging was the bottleneck, not matching (D40, PERF.md).** Matching took
  under 0.1% of a network round trip. The profiler showed that the time went
  to synchronous stderr writes. Making per-order logging opt-in gave 20% more
  throughput. A flat-array order book and a lock-free queue were both turned
  down, with the measurements that ruled them out.
- **A `std::list` per price level, not a `deque` (D2, D3).** Its iterators
  stay valid, so a hash index can cancel any order in O(1) without
  use-after-free risk.
- **Every simulated season is also a test (D57).** Bots trade in lock-step,
  and a shadow order book predicts every fill before it happens. Every fill
  and every dividend cent is checked against independent oracles.
- **Bots can't see the truth (D56).** The real team strengths have no
  accessor, so bots trade only on their own noisy beliefs. A leak there would
  quietly remove the market's reason to trade.
- **Fixing a market where everything went up (D76).** Early seasons
  inflated, because dividends were new money. They are now paid from a pool
  funded by trading fees, and the books balance to the cent at every
  gameweek.

## Quick start

You need CMake ≥ 3.20, a C++20 compiler, Boost (for Beast WebSockets) and
SQLite 3. Asio, nlohmann/json, Argon2 and Catch2 are fetched by CMake on the
first configure.

```sh
brew install cmake boost sqlite        # macOS
cmake --preset debug
cmake --build --preset debug -j
ctest --preset debug                   # also: asan, tsan presets
```

**Simulate a season** (20 bots, market maker, margin, closed economy):

```sh
./build/debug/src/sim/season_sim --seed 42 --bots 20 --mm --margin --economy --metrics
```

**Watch it.** Record a season, then load it in the observer dashboard:

```sh
./build/debug/src/sim/season_sim --seed 42 --bots 20 --mm --record season.jsonl
cd web && python3 -m http.server 8000
# open http://localhost:8000/observer.html and click "Load recording…"
```

**Play it.** The server also serves the page:

```sh
./build/debug/src/sim/season_play --http-port 8080 --bots 16 --mm
# open http://localhost:8080
```

![Play mode: trading window, order book, portfolio and leaderboard](docs/images/play.png)

**Trade on the bare exchange.** This starts the server with TCP order entry
on port 9000 and WebSockets on ports 9001 and 9002:

```sh
./build/debug/exchange_server_main
cd web && python3 -m http.server 8000   # open http://localhost:8000
```

Benchmarks build only under the `bench` preset (Release). See
[benchmarks/README.md](benchmarks/README.md).

## Layout

```
include/exchange/   public headers, one folder per layer
src/                engine, server stacks, custody, simulator, observer, auth
tests/              Catch2 suites: unit_tests (pure layers) and server_tests (networked)
benchmarks/         Google Benchmark microbench, TCP load client, session recorder
web/                trading UI, observer dashboard, play page (no build step)
config/             symbols, clubs, season data, economy, margin, market-maker settings
docs/               decision log, perf log, the plan for each phase
```

## How it was built

Each phase began with a written plan in `docs/` that set a "definition of
done", and was finished only when automated tests proved it. Decisions,
together with the alternatives that were rejected, went into
[docs/DECISIONS.md](docs/DECISIONS.md). Rules that later phases must keep went
into [CLAUDE.md](CLAUDE.md). The project was developed with an AI coding
assistant (Claude Code), and CLAUDE.md is the rulebook every session worked
under.

## Limitations

This is a learning project, not trading infrastructure.

- Auth sessions live in memory, and play mode runs in a single process.
- There are no fault tolerance, replication or kernel-bypass networking.
- It was developed and tested on macOS with Apple clang. Other platforms are
  untested.

The 2024/25 season data in `config/season_2024_25.json` is generated from
public results published by football-data.co.uk (see
`scripts/gen_real_season.py`). This project is not affiliated with the
Premier League or any club.

## License

[MIT](LICENSE)
