# CLAUDE.md — my-exchange

Binding, system-wide decisions and conventions for this build. Every session must
comply. This file states the **rules**; the **reasoning, alternatives, and metrics**
live in [docs/DECISIONS.md](docs/DECISIONS.md) (referenced below as `D1`, `D2`, …).
When a rule changes, update this file *and* add a superseding entry to the log.

---

## Project

A from-scratch exchange, built in phases. **Phase 1** (complete) is the **core
matching engine**: single-threaded, in-memory, single-symbol, no networking, no
persistence, no UI. It is a *library*, driven by tests. See
[docs/phase1-matching-engine-plan.md](docs/phase1-matching-engine-plan.md).

**Phase 1 definition of done:** feed the engine a sequence of orders
programmatically and get correct trades, correct resting-book state, and correct
partial fills — proven by the automated suite, not by eyeballing output.

**Phase 2** (complete) is **concurrency & networking**: wraps the unmodified Phase 1
`MatchingEngine` in a standalone TCP order-entry service — one engine instance per
symbol, each on its own thread, reachable via newline-delimited JSON. See
[docs/phase2-concurrency-networking-plan.md](docs/phase2-concurrency-networking-plan.md)
and `D18`–`D26`.

**Phase 2 definition of done:** run the service as a standalone process, connect
from a genuinely separate client process, submit orders for multiple symbols
concurrently, and get correct fills back — no data races (`tsan`-clean), no
deadlocks, no order lost or duplicated. Proven by
`tests/server/test_integration_multi_client.cpp`, not manual poking.

### Phase 2 binding rules

- **Every order routes through exactly one `SymbolEngineActor`, via
  `OrderRouter`.** No code path may let a connection handler touch a
  `MatchingEngine` or a symbol's queue directly — this is what keeps the
  concurrent service correct (`D12` extended).
- **Two id sequences, never conflated.** A global, router-owned
  `OrderIdAllocator` assigns the only id a client ever sees; each engine's own
  per-symbol monotonic id (`D16`) is a separate internal sequence, reconciled
  by a translation map inside `SymbolEngineActor` (`D21`).
- **Core/server dependency split.** `server_core` (queue/actor/router) depends
  only on `matching_engine` + threads — no Asio, no JSON. `server_net`
  (protocol/connection/server) is the only place those dependencies are
  visible (`D20`).
- **Cross-thread delivery posts through the connection's own strand; shutdown
  waits for that post to complete before the `io_context` is torn down.**
  Never write to a socket inline from a `SymbolEngineActor` thread (`D25`).
- **`tsan` is a mandatory gate** (alongside `debug`/`asan`) for
  `ThreadSafeQueue`, `SymbolEngineActor`, `OrderRouter`, `ConnectionHandler`,
  and `ExchangeServer` (`D26`).

**Phase 3** (complete) is **market data distribution**: a WebSocket feed
(Boost.Beast) alongside order entry, broadcasting book/trade updates to
subscribers per symbol. See
[docs/phase3-market-data-plan.md](docs/phase3-market-data-plan.md) and
`D27`–`D34`.

**Phase 3 definition of done:** two or more independent WebSocket subscribers
receive an identical, correctly-ordered stream; a late subscriber's snapshot
plus live feed is gap-free; a subscriber on one symbol sees nothing from
another; a subscriber whose queue overflows is disconnected cleanly and the
server stays healthy for everyone else. Proven by
`tests/server/marketdata/test_integration_marketdata.cpp`, `tsan`-clean.

### Phase 3 binding rules

- **Order entry (standalone Asio) and market data (Boost.Beast/Boost.Asio)
  are two deliberately separate `io_context` stacks in one process** — they
  never share an executor or socket type, only the `OrderRouter` and
  `MarketDataPublisher` instances (`D27`).
- **Subscribe and unsubscribe route through the same per-symbol actor queue
  as submit/cancel**, never applied directly to the publisher — this is what
  keeps "read snapshot, join the live feed" atomic relative to concurrent
  order activity, and keeps a subscribe/unsubscribe pair from the same
  session from racing each other (`D29`).
- **A per-subscriber outbound queue is bounded; a subscriber that can't keep
  up is disconnected**, never blocks the publishing actor thread and never
  grows memory without bound (`D30`).
- **An acceptor's `close()` must run on the same strand as its own
  accept-loop re-arm**, in both `ExchangeServer` and `MarketDataServer` —
  closing from an arbitrary calling thread races a concurrent `async_accept`
  on another io thread (`D33`).
- **Beast/Boost.Asio executors for the market-data stack are concrete
  (`io_context::executor_type`), never `any_io_executor`** — `strand<any_io_executor>`
  combined with `bind_executor` on a composed Beast operation fails to
  compile in this Boost/Beast version (`D31`).

**Phase 4** (complete) is the **web UI**: a browser front-end (live depth
ladder, trade tape, order form) plus the one new piece of server work it
requires — a browser-reachable **WebSocket order-entry gateway**. See the
build plan and `D35`–`D38`. The frontend is a static `web/` bundle (plain
HTML/CSS/JS, no build); the backend addition is `server_orderentry`.

**Phase 4 definition of done:** open the UI in a browser, watch the book and
trade tape update live from real server events (no polling), submit an order
through the form and see it reach the engine and reflected in the live view,
and recover correctly across a dropped-and-restored connection — no page
reload. The gateway's route-to-the-same-`OrderRouter` behavior is proven by
`tests/server/orderentry/test_integration_gateway.cpp`, `tsan`-clean; the
browser behaviors are verified live.

### Phase 4 binding rules

- **A browser submits orders only through the WebSocket gateway
  (`OrderEntryWsConnection`), which calls `OrderRouter` directly, in-process**
  — never by proxying to the TCP listener, and the TCP order-entry path stays
  for scripts/bots. The gateway is a **third** separate `io_context` stack
  (`D27` extended), sharing only `OrderRouter` + `OutboundSink` with TCP, and
  it draws `SessionId`s from the **same counter** as the TCP acceptor so the
  two never collide on the shared sink (`D35`).
- **Order validation lives in exactly one place, `server_protocol`, shared by
  both the TCP and WebSocket order-entry paths** — never duplicated into the
  Beast target. The UI's `client_tag` is handled **entirely inside the
  gateway** (a strand-local `order_id → tag` map); it is never threaded into
  `OrderRouter`/`OutboundSink`/`SymbolEngineActor` (`D36`).
- **The UI is a pure consumer: no matching, pricing, or book-reconstruction
  logic beyond replaying the server's snapshot+increment protocol** (`D38`).
  Own-order identity comes from the browser's private order-entry connection,
  **not** from tagging the aggregated market-data feed — the ladder may mark
  *that* a level is mine, never *how much* (`D10` preserved) (`D37`).

**Phase 5** (complete) is **performance**: a benchmark harness, profiling, and a
small number of *measured* optimizations — no new features. See the build plan,
`D39`–`D40`, and the full log in [docs/PERF.md](docs/PERF.md).

**Phase 5 definition of done:** reproducible throughput/latency numbers for the
order→match→fill pipeline (microbench + real-TCP end-to-end, replaying a
recorded session); every kept optimization justified by a profiling/benchmark
number, not intuition; at least one measured, repeated improvement; and the full
suite including ASan **and** TSan green after every kept change.

### Phase 5 binding rules

- **Measure first, optimize second, measure again.** No change from the
  candidate list is made without a profiling or benchmark result pointing at it
  first (`D39`). The engine is already ~77 ns/order (12.9 M/s) — it is *not* the
  end-to-end bottleneck, and is not to be "optimized" speculatively (`D40`, and
  the declines logged in [docs/PERF.md](docs/PERF.md)).
- **A faster system with a new data race is a regression.** Every kept
  optimization must pass the full suite **plus ASan and TSan**, same gate as the
  code it touches — sanitizers are part of "done," not optional.
- **Per-order hot-path logging is opt-in** (`EXCHANGE_LOG`), off by default —
  synchronous stderr logging dominated the server's active CPU when on (`D40`).
  Any future hot-path diagnostics must be cheap-when-off in the same way.
- **Benchmarks live in `benchmarks/`, built only under the `bench` preset**
  (Release, optimization on) — never benchmark a Debug/sanitizer build. Input is
  a deterministic recorded session (`record_session`), not fresh random data,
  so before/after comparisons are trustworthy (`D39`).

**Phase 6** (complete) is the **application layer — the Fantasy EPL Exchange**:
broker accounts with cash, share custody, gameweek dividends tied to real match
results, listing/IPO of 20 club symbols, and season-end relegation/promotion —
all built *above* Phases 1–5 as a well-behaved client. New libraries `custody`
(accounts/ledger/dividends/listing/persistence, no Asio/Boost) and `server_app`
(house client, season controller, scheduler, `Application` wiring). See the build
plan and `D41`–`D53`.

**Phase 6 definition of done:** a broker can sign up, receive starting cash, buy
and sell any of the 20 clubs through the existing order-entry path, see cash and
positions update automatically from their own fills, receive a correct
non-negative dividend per gameweek from the record-date snapshot, see a net-worth
leaderboard, and have the system handle one season's relegation/promotion cycle —
with state surviving a restart. Proven by
`tests/server/app/test_integration_brokerage.cpp` + `test_persistence_restart.cpp`,
`tsan`-clean; browser behaviors verified live.

### Phase 6 binding rules

- **The account/money layer is a downstream client, never a change to the core.**
  All account-aware code lives in `custody` + `server_app`; the engine, sink, and
  actor stay account-free. Money is integer `Cents`/`Shares` (1 tick == 1 cent),
  never float (`D41`, golden rule 1 extended).
- **Fill attribution happens at each session→account delivery point via the shared
  `attribute_fill` helper, never in the sink** (the sink is a transport-neutral
  fan-out keyed by order id). Both the gateway and the in-process house attribute
  their own side, so both halves of every trade reach the ledger (`D43`).
- **The idempotency key is `(symbol, fill_seq, side)`** — `fill_seq` is only
  unique within a symbol's engine, so the symbol is mandatory (`D44`). The only
  edits to core server types are the account-neutral `OutboundFill.fill_seq` and
  `OutboundReject.order_id` (`D42`).
- **Ledger integrity is a standing invariant:** for every symbol, `issued ==
  house_remaining + Σ broker holdings`, checkable on demand; the house is a real
  ledger account whose IPO inventory is an explicit issuance (`D45`).
- **`CustodyLedger` is mutex-guarded** (synchronous reads on the order path), and
  every new concurrency component (`CustodyLedger`, `LastTradeCache`,
  `HouseClient`, `Scheduler`, gateway changes) is a mandatory `tsan` gate (`D46`).
- **No short selling:** the gateway atomically checks-and-reserves shares before
  routing a sell, releasing across the order's lifecycle (`D47`).
- **Accounts are gateway-only** (signup/authenticate + token); TCP stays anonymous;
  the browser stays a pure consumer that computes no money (`D49`). Dividends are
  integer cents/share floored at zero, idempotent per gameweek, paid on the
  record-date snapshot (`D53`). Season data is a static-JSON provider behind a
  mockable interface (`D48`); persistence is SQLite write-through, load-on-startup,
  with idempotent listing so a restart restores state (`D52`).

**Phase 7** (complete) is the **season simulator**: a synthetic EPL world
(Elo-based fixture/result generator implementing `SeasonProvider`) plus N
autonomous broker bots trading through the real gateway on an accelerated
clock — a full 38-gameweek season, deterministic from one seed, from one
command (`season_sim`). New libraries `sim_core` (world, beliefs, valuation,
archetypes, shadow book — no Asio/Boost) and `sim_runner` (Beast WS bot
client + `SeasonSimulator` harness). See
[docs/phase7-season-simulator-plan.md](docs/phase7-season-simulator-plan.md)
and `D54`–`D58`.

**Phase 7 definition of done:** one command simulates a full 38-gameweek
season in seconds; the same seed reproduces it byte-for-byte; mixed-archetype
runs show materially more sustained volume and price movement than
single-archetype runs; dividends/custody/leaderboard come from the unmodified
Phase 6 code path; and the belief-isolation boundary is tested. Proven by
`tests/server/sim/test_season_simulator.cpp` + `tests/sim/*`, `tsan`-clean.

### Phase 7 binding rules

- **The simulation feeds the real stack; it never reimplements it.** The world
  is just another `custody::SeasonProvider` (`D48` reused, `D54`); the clock is
  the existing injected `Scheduler::Clock`; dividends/custody/leaderboard run
  the production code. The only Phase 6 edit the phase made is a defaulted
  `operator==` on `Fixture`/`MatchResult`.
- **No bot may access ground-truth world state.** The true Elo ratings are
  private to `SyntheticWorldSimulator` with **no accessor**; `BeliefModel`
  consumes only public value types (listing points, final results) plus its
  own seeded noise — enforced by construction, regression-tested in
  `tests/sim/test_belief_model.cpp` (`D56`). A leak here silently deletes the
  market's reason to trade.
- **Bots are ordinary gateway clients** (signup → authenticated WS session →
  same validation/reservation/attribution path as a browser); no backdoor to
  the router/engine, and the bot shell pre-validates so any gateway/engine
  reject fails the run loudly (`D57`).
- **Every random draw derives from the one master seed** via the `SeedTree`
  (world stream + per-bot streams); no component touches system entropy. Never
  iterate an unordered container on a decision or report path (`D55`).
- **Determinism comes from the lock-step protocol + shadow-book oracle:** one
  action in flight at a time, every socket read an exact count predicted by
  `ShadowBook::preview`, cancels fenced by a portfolio round trip, and every
  fill and dividend cent validated against independent oracles — a simulated
  season is also a continuous differential test. No sleeps, no polling, no
  timeouts as synchronization (`D57`).
- **Archetypes stay simple heuristics** (a few readable rules each — no ML),
  scaled by parameter-randomized instantiation via `make_bot_fleet`, never by
  hand-authoring N bots (`D58`).

**Phase 8** (complete) is the **season observer dashboard**: one unified,
sequenced season recording (trades with both account identities, dividends,
match results, gameweek boundaries — plus initial listings/accounts and the
relegation settlement), a read-only observer WebSocket feed serving it, and a
spectator web dashboard whose every panel is a pure projection of the
recording up to one shared scrub position. New libraries `observer_core`
(event/recording/JSONL codec/projections — custody types + JSON only, no
Asio/Boost) and `server_observer` (the Beast feed). See
[docs/phase8-visualizer-plan.md](docs/phase8-visualizer-plan.md) and
`D59`–`D62`.

**Phase 8 definition of done:** watch a running simulated season live
(leaderboard, tape, holdings, results, dividends updating from the feed);
load a completed recording and scrub to any gameweek seeing verifiably
correct historical state; live and replay demonstrably one code path (one
`currentSequence` value); no code path in the feed or dashboard can mutate
exchange/ledger state. Proven by `tests/server/sim/test_season_observer.cpp`
+ `tests/server/observer/test_observer_server.cpp` + `tests/observer/*`,
`tsan`-clean; browser behaviors verified live.

### Phase 8 binding rules

- **The recording is appended only by the season harness, on its orchestrator
  thread, at observation points the lock-step protocol has already verified**
  (fills matched to the shadow book, dividends past the oracle check) — never
  by server-side taps into Phase 6, which stays untouched. Initial conditions
  (`AccountCreated`/`Listing`) and season-end (`RelegationSettlement`) are
  events in the same log, so every projection derives from the log alone.
  Same-seed seasons reproduce the recording byte for byte (`D59`).
- **Every dashboard view is a pure function of the recording up to a sequence
  number** — signature `(const SeasonRecording&, uint64_t)`, no hidden state.
  Projections replay the production money rules exactly and are cross-checked
  against the live `CustodyLedger`/`SeasonController` at every gameweek
  boundary in the capstone test; the dashboard's JS mirrors these tested C++
  semantics (`D60`).
- **The observer feed is a fourth, deliberately separate Beast stack
  (`D27` extended), read-only by construction:** it is handed only the
  `SeasonRecording` — no router, no sink, no ledger — is never composed into
  `ExchangeServer`, closes any connection that sends a frame, and delivers by
  catch-up reads from the log (the log is the buffer) rather than `D30`'s
  bounded queues. The public and per-broker feeds are untouched (`D61`).
- **The dashboard stays no-build vanilla JS + pinned-CDN Chart.js** (a
  deliberate, recorded reversal of Phase 4's chart deferral): one central
  state object, per-panel render functions, renders throttled to a fixed
  rate; live mode is `currentSequence` pinned to latest, never a second code
  path; the page never sends on its socket (`D62`).

**Phase 9** (complete) is the **market maker**: one always-on HFT liquidity
provider quoting a two-sided market on every symbol, earning the spread,
managing inventory risk with skew + a taker unwind, and defending itself
around match-result information shocks with a per-symbol quote-window state
machine — all as an ordinary gateway client, seeded structurally long like the
underwriter (no shorting exemption). The MM's decision core (fair value,
quoting policy, order manager, P&L, risk) lives in `sim_core`
(`market_maker.{hpp,cpp}`, pure — no Asio/Boost); the `SeasonSimulator` grows a
`MarketMakerParticipant` shell that drives it in lock-step. See
[docs/phase9-market-maker-plan.md](docs/phase9-market-maker-plan.md) and
`D63`–`D66`.

**Phase 9 definition of done:** the MM quotes all symbols through a full
simulated season without intervention; a seeded A/B shows measurably tighter
effective spreads and far more two-sided books with it present; the
quote-window state machine demonstrably cuts adverse-selection losses versus a
naive always-tight config; the kill switch and position/unwind limits each
trigger in testing exactly as specified; and season-end P&L decomposes into
spread capture + inventory mark + dividends and reconciles to net worth minus
starting cash to the cent. Proven by `tests/sim/test_market_maker.cpp` +
`tests/server/sim/test_market_maker_season.cpp`, `tsan`-clean.

**Phase 10** (complete) is **short selling & margin**: lifting the no-short
restriction across the whole system. `Position.qty` was already signed
(nothing to change there); this phase adds the genuinely new machinery — a
`MarginEngine` (continuous mark-to-market, latched breach detection), a
`LiquidationExecutor` (the one deliberately privileged actor, still a genuine
gateway client), pay-in-lieu dividends for shorts, and an aggregate
short-interest cap — plus amendments across every prior phase: the gateway's
sell validation, Phase 7 bot archetypes (real shorting + a new
`short-biased skeptic`), and the Phase 9 market maker's inventory constraint.
See [docs/phase10-short-selling-plan.md](docs/phase10-short-selling-plan.md)
and `D67`–`D75`.

**Phase 10 definition of done:** any account can sell shares it doesn't hold,
subject to margin; short positions carry correct dividend obligations; an
undercollateralized account is automatically force-liquidated, landing in a
defined insolvent state if the gap is unrecoverable; the signed-position
conservation invariant (plus a new margin-consistency companion check) holds
through a full shorting-enabled simulated season; and an engineered short
squeeze produces a visible, stable, ledger-consistent cascade of margin calls
and forced buy-ins. Proven by `tests/server/custody/test_margin_engine.cpp` +
`test_liquidation_executor.cpp` + `tests/server/sim/test_short_squeeze.cpp`,
`tsan`-clean.

**Phase 11** (complete) is **market balance & calibration**: a retrofit against
the observed "every club trends up, momentum-bot monoculture" pathology. It
turns the money layer from an *open* economy (dividends were unfunded new money)
into a *closed* one via a new ledger-owned **Dividend Pool**, funded by a
transaction fee (double duty as trend-dampening friction) + a slice of IPO
proceeds, drained by pool-funded dividends; rebalances the bot population toward
the price-discovering archetypes (fundamentalist/contrarian/skeptic, which now
short); adds a starting-cash distribution; and establishes measurable balance
metrics (breadth, performance-price correlation, fundamentalist engagement,
archetype dispersion). All application-layer, over the untouched Phases 1–5. See
[docs/phase11-market-balance-plan.md](docs/phase11-market-balance-plan.md) and
`D76`–`D78`.

**Phase 11 definition of done:** a reseeded closed-economy season shows a
positive, non-trivial performance-price correlation (the market prices merit,
not just inflates); a genuine spread of club returns; a leaderboard with real
archetype diversity; the closed-economy invariant (Σ account cash + pool ==
initial allocation) holding to the cent at every gameweek boundary; and a pool
that neither depletes to sustained zero nor grows without bound — all against
concrete metrics, not eyeballed. Proven by
`tests/server/custody/test_dividend_pool.cpp` +
`tests/observer/test_season_metrics.cpp` +
`tests/server/sim/test_market_balance_season.cpp`, `asan`/`tsan`-clean.

### Phase 11 binding rules

- **The economy is closed, and cash is conserved.** All Phase 11 money lives in
  a ledger-owned `DividendPool`; the transaction fee (both sides of every fill),
  the house's IPO-proceeds diversion, and short pay-in-lieu fund it, and
  pool-funded dividends drain it — every movement conserving, so `Σ(all account
  cash) + pool` is a standing invariant checkable on demand
  (`total_system_cash`), the cash companion to Phase 6's share-conservation
  check (`D76`). Rates are integer basis points; **money never touches float**
  (golden rule 1 extended).
- **A dividend payout never overdraws the pool.** Shorts are collected first,
  then longs are paid from the pool in full or at a per-row pro-rata haircut with
  denominator `total_long_owed` — Σ payouts ≤ pool, so the pool never goes
  negative; the haircut is a visible tuning consequence, not an exception. The
  season harness's independent oracle reconstructs the identical haircut and
  still verifies every credited cent (`D77`).
- **The whole closed economy is one opt-in switch, default off.** A
  default-constructed `EconomyConfig` (all-zero, `pool_funded_dividends` false)
  reproduces pre-Phase-11 behavior byte for byte; the archetype rebalance
  (`archetype_cycle`) and cash distribution (`broker_cash_market_cap_fraction`,
  `cash_lognormal_sigma`) are likewise default-off, so each is a clean
  single-variable calibration knob and every prior-phase season/test is
  unaffected (`D78`).
- **Price is still never manipulated** (`D76`, upholding Phase 1): no component
  writes a price or sets a reference the book must respect. Any ex-dividend
  effect must emerge from bots' own valuations, never from the dividend engine
  touching the book.
- **Metrics and dashboard panels are pure recording projections.** The four
  balance metrics and the two new panels (pool-over-time, performance-vs-price
  scatter) are pure functions of the `SeasonRecording` in `observer_core`;
  archetype identity is parsed from the recorded account name, and the browser
  replays the tested C++ money rules including the recorded per-trade
  `fee`/`pool_diversion` (`D62` preserved, `D78`).
- **`tsan` extends to the pool path:** the pool is mutated from gateway strands
  and actor threads through the mutex-guarded `CustodyLedger`, same
  architectural position and gate as the ledger itself.

**Phase 12** (complete) is the **underwriter/market-maker split & float
calibration**: undoing Phase 9's merge of the two roles. The underwriter (the
house) distributes IPO inventory over a bounded stabilization window then
retires the remainder to inert treasury; the market maker becomes genuinely
inventory-neutral (target position zero, asks supported by Phase 10 shorting
rather than owned inventory); total float is recalibrated against aggregate
deployable capital; and the MM's spread is checked against the Phase 11
transaction fee. Four new calibration metrics (float utilization, price
stickiness, MM fee-drag, MM directional exposure) measure it. See the build
plan and `D79`–`D81`. All application-layer, over the untouched Phases 1–5, 8,
10.

**Phase 12 definition of done:** a reseeded full-season run shows the MM's P&L
no longer dominated by inventory marks (its directional exposure trends toward
zero) and its fee-adjusted spread capture positive; unsold IPO inventory
converts to treasury at the stabilization-window boundary with no persistent
wall; and price stickiness drops materially when float is sized down — each
effect attributable to a single change. Proven by
`tests/server/sim/test_underwriter_stabilization.cpp` +
`tests/observer/test_season_metrics.cpp` +
`tests/server/sim/test_market_maker_season.cpp`, `asan`/`tsan`-clean.

### Phase 12 binding rules

- **One account, one objective — the split is permanent.** The underwriter
  (bounded distribution) and the market maker (persistent neutral liquidity)
  are two accounts with two jobs, never merged again for convenience — that
  merge is exactly what caused the symptoms this phase fixes (`D79`, supersedes
  Phase 9 §3.1).
- **The underwriter's ask is a bounded window ending in inert treasury**, never
  a static all-season wall and never a perpetual drip. Treasury shares stay in
  the house account (share conservation still holds) but are withdrawn from the
  book and excluded from float. The reprice is clamped to stay a maker (never
  crossing bids), and is driven at quiet gameweek boundaries so the lock-step
  protocol and byte-for-byte reproduction are preserved (`D79`).
- **The market maker uses shorting as its primary tool, not inventory
  ownership** — `inventory_neutral` means target position zero everywhere, no
  seed, asks bounded by margin (`D80`, the payoff of Phase 10 §4). Its
  spread must clear the round-trip transaction fee (`clears_fee`) before any
  full-season P&L is trusted — a standing check re-run whenever the fee rate or
  the spread changes (`D80`).
- **Float sizing is a first-class, live calibration target**, sized against
  aggregate deployable capital, not a one-time constant — revisited whenever
  the cash-distribution assumptions change (`D81`). Every Phase 12 knob is
  default-off, so pre-Phase-12 seasons reproduce byte for byte, and each is a
  single-variable A/B lever.
- **Directional exposure is measured on the MM's INVENTORY value, not its net
  worth** — dividends swamp a net-worth-based signal, so the metric correlates
  Σ(position × price) against a market index (`D81`).

**Phase 13** (complete) is the **human application layer**: a person registers
and logs in over the web (self-hosted auth: Argon2id password hashes,
in-memory session tokens), automatically receives a fixed £2,000 grant, trades
club shares against the live bot fleet, and drives the season forward at their
own pace — an open trading window (bots on a wall-clock cadence), then a
human-triggered resolve, gameweek by gameweek. New libraries `auth_core`
(register/login/sessions — no Asio/Boost/custody), `server_web` (Beast HTTP:
static `web/` bundle + JSON play API behind an abstract `PlayApi`), and
`sim_play` (`GameweekController` state machine + `PlayService` adapter); one
new executable `season_play`; frontend `web/play.{html,js,css}`. See
[docs/phase13-human-application-plan.md](docs/phase13-human-application-plan.md)
and `D82`–`D86`.

**Phase 13 definition of done:** register and log in over the web (password
stored only as a hash), hold exactly £2,000, place orders that match live
against bot activity with cash/positions updating in the same custody ledger,
step through gameweeks by explicit command only (the season never leaves a
trading window on its own), and complete a mini season ranked on the same
leaderboard as the bots. Proven by `tests/auth/test_auth_service.cpp` +
`tests/server/play/test_gameweek_controller.cpp` + `test_play_mode.cpp`,
`tsan`-clean; browser behaviors verified live.

### Phase 13 binding rules

- **The human trades as an orchestrator-mediated lock-step participant, never
  a direct gateway socket** (`D82`). Human orders execute on the one
  orchestrator thread as complete lock-step actions (shadow preview,
  exact-count reads, maker-frame draining via `kFirstHumanOwner = -4 - k`),
  through a real authenticated gateway session — same
  validation/reservation/attribution as every client. A browser must never
  open its own order-entry WebSocket into a lock-step season.
- **`SeasonSimulator::run()` and the paced driver are one code path.** run()
  is exactly `start(); {begin_gameweek; day rounds; resolve_gameweek}*;
  finish()` — any change to season semantics goes into the shared steps, never
  into one driver, so headless seasons keep reproducing byte for byte (`D83`).
  The only exit from `TRADING_WINDOW` is an explicit human `advance()`;
  `RESOLVING` runs as one batch inside that command.
- **Money amounts never travel on the signup wire.** The £2,000 grant is the
  in-process `AccountRegistry::signup(name, cents)` overload (trusted
  application layer only); the WS session then authenticates with the returned
  token (`D84`).
- **Auth is bare-minimum in scope, correct in what exists** (`D85`): passwords
  only ever stored as Argon2id encoded hashes (the vendored `argon2_ref`
  target is the phase's single new dependency), sessions are random opaque
  tokens, and auth state is deliberately in-memory — the one thing not
  reconstructable from the Phase 8 event log.
- **`server_web` is a fifth deliberately separate Beast stack, pure
  transport** (`D27` extended, `D86`): its only collaborator is the abstract
  `PlayApi` (implemented by `sim_play`'s `PlayService`) — no router, sink,
  ledger, or sim dependency, never composed into `ExchangeServer`. The play
  page stays a pure consumer (`D38`): live book/tape from the public
  market-data WS, portfolio/phase from `/api/state` polling (a recorded v1
  choice), no money computed in the browser.
- **`tsan` extends to the play path:** `HttpServer`, the `GameweekController`
  command queue, and `AuthService` are crossed by HTTP io threads and the
  orchestrator — same gate as every prior concurrency seam, driven by
  `test_play_mode.cpp`.

### Phase 9 binding rules

- **The market maker is a client, seeded like the house — never a privileged
  component.** It signs up over the gateway as a normal broker, buys its
  opening inventory from each club's IPO ask (no shorting exemption, `D47`
  intact), and glides its per-symbol `target_position` from that seed to zero
  across the season. Same order-entry/custody/public-feed path as a browser or
  a Phase 7 bot; no router/engine backdoor (`D63`, extends `D57`/`D32`).
- **No ground truth, ever.** Fair value is an EWMA of the public tape blended
  with the visible non-own book midpoint; the only forward knowledge is the
  public fixture calendar. It never reads the world's true Elo or sees a result
  early — same belief-isolation boundary as the bots (`D56`/`D65`).
- **Risk controls are constitutive and come first.** The latching loss-limit
  kill switch (cancel-all + halt-until-explicit-restart), per-symbol
  `max_position`, global `max_gross_exposure`, and the explicit logged taker
  `unwind` are checked BEFORE any quote and are tested as first-class behavior,
  not bolted on after the strategy works (`D64`, plan §3.4). `QuotingPolicy`,
  `FairValueModel`, and the FIFO `PnlLedger` are pure functions of their inputs;
  every strategy knob lives in `config/market_maker.json`, never in code
  (`D64`, plan §3.5).
- **The MM runs the same lock-step protocol as the bots.** One action in flight
  at a time, every order previewed against its shadow book, every fill read by
  exact count (a bot taker that crosses an MM quote drains the MM's own maker
  frame via `kMarketMakerOwner == -2`), every cancel fenced by a portfolio
  round trip, and its engine's FIFO position/derived cash cross-checked against
  the ledger echo every turn. It is opt-in (`SeasonConfig::market_maker`) so
  pre-Phase-9 seasons reproduce byte for byte, and it signs up AFTER the bots so
  their account ids are unchanged (`D63`).
- **Adverse selection is measured over the POST-result window.** Because
  beliefs are strictly isolated there is no pre-result informed flow; the MM's
  disadvantage is the in-match + post-result settling window, where the defended
  MM pulls (zero exposure) and a naive always-tight MM is picked off. The A/B
  liquidity metric penalizes one-sided/empty books as untradeable and is sampled
  per trading round, not at the post-result gameweek close (`D65`).

### Phase 10 binding rules

- **`CustodyLedger::try_reserve_sell` is the one atomic gate** for a sell
  beyond held position — resulting-position check, initial margin, and the
  aggregate short-interest cap, all under a single lock acquisition. A
  two-call design (a sibling `try_open_short`) is rejected: it would reopen a
  cross-account TOCTOU on the shared cap (`D68`). `BrokerageContext::
  margin_config`/`margin_engine` are nullable; null reproduces pre-Phase-10
  behavior exactly (shorting refused outright), so a deployment that hasn't
  opted in is unaffected.
- **`MarginEngine` re-marks synchronously from three event hooks** — a
  position change, a price tick, a dividend payout — never scheduler-tick
  polling (`D69`). Breach detection is latched (fires once per breach
  episode); the per-symbol shorting-accounts index is an ordered `std::set`,
  never `unordered_set` (`D55` — it decides recheck/fire order).
- **`LiquidationExecutor` is the one deliberately privileged actor, privileged
  in authority only.** It authenticates as the reserved `LIQUIDATOR_ACCOUNT`
  via an out-of-band token (never signup) and submits through the SAME
  gateway as any client, via a new `on_behalf_of` field the server accepts
  ONLY from that account (`unauthorized_on_behalf_of` otherwise). `on_behalf_of`
  lives in the WS-only `GatewayRequest`, never the shared `NewOrderMessage`/
  `protocol_codec` — the plain-TCP path is untouched (`D70`). Its decision
  core (largest-short-liability-first, bounded marketable-limit price,
  incremental close-recheck-continue) is pure and transport-agnostic, same
  split as the Phase 9 MM (`D66`).
- **Shorts pay dividends unconditionally** (`credit != 0` replaces
  `credit > 0` in `DividendEngine::pay`); per-share stays floored at zero
  (`D53` intact). A payout-induced breach is re-checked synchronously inside
  `pay()`, closing the lock-window arbitrage (`D71`).
- **The aggregate short-interest cap is checked atomically alongside initial
  margin, never separately** — no borrow/lend market (`D72`, plan §3.2). Any
  client-side headroom estimate (`custody::max_additional_short`, used by bot
  shells and the MM's `RiskManager`) must respect BOTH constraints, and a
  legitimate rejection racing another account's concurrent short
  (`short_interest_cap_exceeded`, `insufficient_margin`) is not a client
  defect — the season harness treats exactly these two reasons as non-fatal.
- **Insolvency is a defined, latched terminal state, no path back**
  (`MarginEngine::mark_insolvent`/`is_insolvent`). The gateway rejects any new
  order from an insolvent account; a client must check first rather than
  attempt one (`D73`).
- **Forced liquidation is processed only at lock-step round boundaries**, never
  from inside the breach handler or mid-turn — `MarginEngine`'s handler only
  enqueues the account; `SeasonSimulator::process_liquidations` drains the
  queue after every trading round and after each gameweek's payout, retrying a
  thin-book stall on the next round itself (the breach latch won't re-fire).
  A liquidation order's resting remainder is cancelled immediately within the
  same action, so no other participant ever needs to special-case
  `kLiquidatorOwner` as a maker (`D74`).
- **Observer events extend additively**: `MarginCall`, `ForcedLiquidation`,
  `Insolvency`, reusing existing fields where identical, two new ones
  (`equity`, `short_liability`) where nothing fit. `MarginCall` is recorded
  directly from the breach-handler callback — already the harness's own
  thread, already verified, no separate check needed (`D75`).

---

## Golden rules (non-negotiable)

1. **Price is an integer number of ticks. Never floating point, anywhere in the
   engine.** No `float`/`double` touches a price or quantity. Human-readable
   conversion happens only at a UI boundary that does not exist in Phase 1. (`D1`)
2. **The public interface is the only way to touch the book.** Callers and tests go
   through `submit_order` / `cancel_order` / `get_book_snapshot` (+ the construction-
   time fill sink). No reaching into internals — the book is fully private (PImpl).
   This is what keeps the Phase 2 network wrapper trivial. (`D5`, `D12`)
3. **The engine knows nothing about symbols, threads, networks, or the clock.** One
   `MatchingEngine` instance = one symbol. No symbol argument exists anywhere. No
   locks/atomics/I/O/`system_clock`. (`D12`, `D14`)
4. **Test-first.** No engine behavior is written before a failing test demands it.
   Use the `tdd-feature` skill. (see `docs/DECISIONS.md` "Results")
5. **Validate at the boundary; never crash on bad input.** Invalid input returns a
   `Rejected` result — never `assert`, `throw`, or UB, in debug or release. (`D13`)

---

## Core types (`include/exchange/types.hpp`) — `D1`

| Type      | Definition        | Notes |
|-----------|-------------------|-------|
| `Price`   | `std::int64_t`    | integer ticks; signed so `price <= 0` is *validatable*, not wrapped |
| `Qty`     | `std::int64_t`    | discrete units; signed so a negative qty is a rejectable value, not a huge unsigned |
| `OrderId` | `std::uint64_t`   | monotonic, **engine-assigned**; `0` = `NO_ORDER_ID` sentinel |
| `Side`    | `enum class {Buy,Sell}` | |
| `OrderType` | `enum class {Limit,Market}` | extend later (IOC/FOK/iceberg) without restructuring the loop |

Bounds `MAX_QTY` / `MAX_PRICE` are documented placeholders (`D13`); adversarial
input beyond them is rejected. Any future `notional = price*qty` must use `__int128`
or an overflow-checked multiply — do **not** silently multiply two `int64`s.

## The book (private, in `src/`) — `D2`, `D3`, `D4`

- Each price level is a **`std::list<Order>`** (NOT `deque`/`vector`). Enqueue =
  `push_back` (time priority), match = `front()`, remove = `pop_front()`/`erase(it)`.
  `std::list` nodes have **stable iterators/addresses**, which is what makes O(1)
  cancel-by-id and in-loop references safe. `deque`/`vector` invalidate handles on
  middle-erase/realloc → use-after-free. This is a **deliberate deviation** from the
  plan's `deque`.
- `std::map<Price, std::list<Order>, Cmp>` per side: bids `std::greater` (highest
  first), asks `std::less` (lowest first).
- **Cancel index:** `std::unordered_map<OrderId, Locator>` where
  `Locator{ Side, Price, std::list<Order>::iterator }`. Cancel/lookup is O(1) via the
  index — **never** a linear scan. The index entry is created when an order rests and
  erased on **both** removal paths: explicit cancel **and** fully-filled `pop_front`
  in the match loop. Stale entries = dangling iterators = bug.
- `Order` is stored **by value** in the list node (the list is its single owner). No
  `Order*` / `shared_ptr` in the book.

## Book invariants (assert in debug) — `D11`

After every operation: (1) no market order ever rests; (2) no resting order has
`qty <= 0`; (3) no empty price level remains in either map (erase the key the moment
its list empties); (4) `id_index` holds an entry for **exactly** the currently-resting
orders.

---

## Public interface (`include/exchange/matching_engine.hpp`) — `D5`

```cpp
class MatchingEngine {                       // move-only; book hidden via PImpl
public:
  using FillSink = std::function<void(const Fill&)>;
  MatchingEngine();
  explicit MatchingEngine(FillSink on_fill); // audit/replay seam (D9)

  SubmitResult submit_order(const OrderRequest& req);
  bool         cancel_order(OrderId id);
  BookSnapshot get_book_snapshot(std::size_t depth = SIZE_MAX) const;
};
```

- **Input is `OrderRequest{ side, type, price, qty }`** — carries **no** id /
  original_qty / timestamp. The engine assigns those. This is the trust boundary: a
  (future) network client cannot forge ids. (`D5`)
- **`submit_order` returns `SubmitResult{ status, id, fills, reject_reason,
  resting_qty }`** — a bare `vector<Fill>` cannot carry the assigned id, an
  accept/reject signal, or a reason, so it is not used. (`D5`)
  - `status`: `Rejected` (bad input) · `Accepted` (0 filled — rested, or market into
    empty book) · `Filled` (fully filled) · `PartiallyFilled` (0 < filled < original).
  - `id` = `NO_ORDER_ID` when `Rejected`. A rejected submit does **not** consume an
    id — accepted ids stay contiguous. (`D16`)

## Matching semantics

- **Trade price = the resting (maker) order's price, always.** Price improvement
  goes to the aggressor. Never the incoming price, never a midpoint. (`D6`)
- **Crossing is inclusive at the touch:** buy crosses iff `price >= best_ask`; sell
  iff `price <= best_bid`. A limit exactly at the opposite touch **trades**. Market
  orders skip the price test and cross any non-empty opposite side. The loop
  re-reads best level / front each iteration; nothing is hoisted. (`D7`)
- **Market order, insufficient liquidity:** fill what's available, **discard** the
  remainder — a market order never rests (it has no price). Market into an empty book
  → zero fills, discarded, `status=Accepted`, **not** `Rejected` (empty book is a
  market condition, not bad input). The price field on a market order is ignored and
  **not** validated. (`D8`)
- **Time priority** = list FIFO within a level + monotonic engine `OrderId` as the
  deterministic secondary tiebreak. **No wall-clock timestamp** is stored or read. A
  resting remainder keeps its original arrival position. (`D14`)
- **Self-trade prevention is out of scope** for Phase 1 (no owner/account field yet).
  (`D15`)

## Fills / audit stream — `D9`

`Fill{ resting_order_id, incoming_order_id, aggressor_side, trade_price, trade_qty,
sequence }` is an **immutable value** (copyable, serializable, `operator==`
defaulted). **One Fill per (resting, incoming) match** — same-price makers are never
aggregated. Fills within a submit are ordered best-price-first then FIFO-within-level
(deterministic for replay). The same Fill stream is both returned in `SubmitResult`
and pushed to the construction-time `on_fill` sink, from the **same** point in the
match loop.

## Book snapshot — `D10`

`get_book_snapshot(depth)` returns `BookSnapshot{ vector<PriceLevel> bids, asks }`
with `PriceLevel{ price, aggregate_qty, order_count }`. Bids highest-first, asks
lowest-first, each truncated to `depth` levels (default: all). **Aggregated per level
only** — individual orders/ids/arrival are never exposed. Empty levels never appear.

---

## Deferred (not precluded) — `D17`

Not built in Phase 1, but the design leaves room: **IOC/FOK/iceberg** order types
(extend `OrderType` + the match branch); a **`client_tag`** correlation token and an
**`owner`/account** field on `OrderRequest` (add when Phase 2 / STP need them — these
are internal types, cheap to extend then); an **`available_qty_against` dry-run**
helper (add with FOK/IOC). Do not add these speculatively.

---

## Build & test conventions

- **C++20**, CMake ≥ 3.20, Catch2 v3 (fetched). Engine target is strict:
  `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`. Don't silence a warning
  without a documented reason. (`D0`)
- Inner loop: `cmake --preset debug && cmake --build --preset debug && ctest --preset
  debug` (skill: `run-tests`). **Before declaring any engine change done, also run the
  `asan` preset** — the engine's likeliest bug is iterator/reference invalidation,
  which plain Debug passes and ASan/UBSan catch.
- **Phase 2 additionally requires the `tsan` preset** for anything touching
  `ThreadSafeQueue`/`SymbolEngineActor`/`OrderRouter`/`ConnectionHandler`/
  `ExchangeServer` — `asan`/`tsan` are mutually exclusive (`D26`). Phase 3
  extends this to `MarketDataPublisher`/`MarketDataConnection`/
  `MarketDataServer`; Phase 4 to `OrderEntryWsConnection`/`OrderEntryWsServer`;
  Phase 8 to `SeasonRecording`/`ObserverConnection`/`ObserverServer`; Phase 10
  to `MarginEngine`/`LiquidationExecutor` (both touched from multiple
  `SymbolEngineActor`/gateway-strand threads, same architectural position as
  `CustodyLedger`); Phase 7's season capstone drives all of them at once and
  is part of the same gate — Phase 9's market-maker season capstone
  (`test_market_maker_season.cpp`) drives that whole stack again under the MM's
  heavy quote traffic (`D63`), and Phase 10's engineered short-squeeze capstone
  (`test_short_squeeze.cpp`) drives it once more under a cascading
  margin-call/forced-liquidation load.
- Server library split: `server_core` (actor/queue/routing, no Asio/JSON),
  `server_protocol` (the order-entry wire codec, shared by both order-entry
  transports — no Asio/Boost), `server_net` (TCP order entry, standalone
  Asio), `server_marketdata` (WebSocket market data, Boost.Beast),
  `server_orderentry` (WebSocket order-entry gateway, Boost.Beast), and
  `server_observer` (the Phase 8 read-only spectator feed, Boost.Beast —
  never composed into `ExchangeServer`). Boost stays out of `server_net` —
  only the WebSocket targets see it (`D27`, `D36`, `D61`).
- Phase 7 mirrors the split: `sim_core` (world/beliefs/valuation/archetypes/
  shadow book; custody types only, no Asio/Boost) and `sim_runner` (Beast WS
  bot client + season harness; links `server_app`). The `season_sim`
  executable is the phase's single command (`--seed/--bots/--gameweeks/...`;
  Phase 8 adds `--record/--observer-port/--pace-ms`; Phase 9 adds
  `--mm/--mm-config/--mm-naive`). Phase 8 mirrors it again: `observer_core`
  (recording/codec/projections; custody types + JSON only) and
  `server_observer` (the Beast feed). Phase 9's MM decision core
  (`market_maker.{hpp,cpp}`) lives in `sim_core`; its transport shell
  (`MarketMakerParticipant`) lives in `sim_runner` beside the season harness
  (`D66`). Phase 10's decision cores (`margin_engine.{hpp,cpp}`,
  `liquidation_executor.{hpp,cpp}`) live in `custody` (pure, alongside
  `custody_ledger`/`dividend_engine` — no new build deps); the liquidator's
  transport shell (`LiquidationParticipant`) lives in `sim_runner` beside the
  MM's, reusing the same `GatewayBotClient` (`D70`).
- Phase 13 mirrors the split once more: `auth_core` (`src/auth`, pure — no
  Asio/Boost/custody), `server_web` (`src/server/web`, Beast HTTP, sees only
  the abstract `PlayApi`), and `sim_play` (`gameweek_controller` +
  `play_service` — the one target that sees both the sim and the web/auth
  sides). `season_play` is the phase's single command
  (`--http-port/--web-root/--cadence-ms/--human-cash` plus season_sim's flag
  surface). The vendored Argon2 reference build (`argon2_ref`) is the only C
  target in the tree.
- Two test executables: `unit_tests` (Phase 1 engine + dependency-light
  `server_core` + `custody` + `sim_core` + `observer_core` + `auth_core`) and
  `server_tests` (`server_net` + `server_marketdata` + `server_orderentry` +
  `sim_runner` + `sim_play` + `server_observer`: protocol/networking, order
  entry, market data, the browser gateway, the season-simulator capstone, the
  observer feed/recording capstone, and the Phase 13 play-mode HTTP capstone).
  Both run under a single `ctest` invocation.
- The browser front-end is a static `web/` bundle (no build step) — see
  `web/README.md` for running it against `exchange_server_main` (`D38`).
- Benchmarks (`benchmarks/`) build only under the `bench` preset (Release +
  `EXCHANGE_BUILD_BENCHMARKS`, tests off), which fetches Google Benchmark —
  never benchmark a Debug/sanitizer build. See `benchmarks/README.md` (`D39`).
- `tsan` links a small `tsan_suppressions.cpp` (only when `EXCHANGE_TSAN` is
  on) that suppresses one confirmed-benign upstream Asio false positive
  (`D34`) — as an `OBJECT` library linked directly into each executable, not
  buried inside a static archive, since nothing in our own code calls its
  `__tsan_default_suppressions` hook and an unreferenced `.o` inside a
  `.a` gets dropped by the linker.
- `cmake` lives at `/opt/homebrew/bin`. If not found: `export
  PATH="/opt/homebrew/bin:$PATH"`.

## Coding conventions

- Everything in namespace `exchange`. Public headers under `include/exchange/`,
  `#pragma once`, include what you use.
- Keep the match loop allocation-light; no unnecessary `Order` copies in the hot path.
- Never hold a reference into a list node across the `pop_front`/`erase` that removes
  it, or across erasing the whole level. Read what you need, then mutate/erase.
- One behavior per `TEST_CASE`, named in plain language. Never weaken a test to make
  it pass; if an expectation was wrong, fix it and say why.

## Skills for this build

- **`run-tests`** — configure/build/run the suite (debug + asan + tsan,
  `unit_tests`/`server_tests`, single-test filter).
- **`tdd-feature`** — the strict red→green→refactor loop for an engine feature.
- **`record-decision`** — append to `docs/DECISIONS.md` and sync this file.
- **`run-server`** — build and launch `exchange_server_main`, drive it by hand
  over a raw TCP connection to manually verify the wire protocol and
  lifecycle logging.
