# Phase 9 Build Plan — The Market Maker (HFT Liquidity Provider)

**Scope:** A dedicated, always-on market-making bot that provides continuous two-sided liquidity across all 20 club symbols — quoting a bid and an ask at all times, earning the spread, managing inventory risk, and defending itself around match-result information shocks. This is the most sophisticated single client in the system, and the one where the "HFT" character of the original project vision (react fast, measure latency, manage risk in real time) actually gets built. It connects through the same order-entry gateway and custody ledger as every other participant — same discipline as Phases 6–8: a client of the system, never a privileged internal component.

**Definition of done:** The MM runs a full simulated season (Phase 7) quoting continuously on all symbols, measurably tightens spreads and increases fill availability versus a season run without it, survives every gameweek's result shocks without breaching its risk limits, and ends the season with its P&L — positive or negative — fully explained by its own decision log rather than mysterious.

**Dependency:** Phases 1–8 complete. Phase 7's simulator is the MM's test environment; Phase 8's dashboard is how you'll watch and debug its behavior (a strong practical payoff for having built the observer view first).

---

## 1. Research Phase

### 1.1 The economics to internalize first: spread capture vs. adverse selection

A market maker earns money one way — buying at its bid, selling at its ask, pocketing the difference — and loses money one dominant way: **adverse selection**, being on the wrong side of trades against someone who knows something. In your market, "someone who knows something" has a precise form: bots reacting to a match result faster than the MM updates its quotes. Understand this trade-off as *the* central tension of market making before designing anything: every design decision below (spread width, quote sizes, inventory skew, match-window behavior) is managing the balance between capturing spread from uninformed flow and avoiding being picked off by informed flow.

### 1.2 Concepts to understand
- **Fair value estimation** — the MM's own running estimate of where a symbol *should* trade, distinct from where it currently trades. Simplest viable model: an EWMA (exponentially weighted moving average) of recent trade prices, possibly blended with the current book midpoint. It doesn't need to be sophisticated; it needs to be *fast to update* and *never stale across a result event*.
- **Inventory skew** — covered conceptually in the early design discussion, now to be built for real: as the MM accumulates a long position in a symbol, it shifts both quotes down (making its ask more attractive, its bid less) to nudge itself back toward its target inventory; and vice versa. This is the core risk-management mechanic — a MM without skew accumulates a large one-sided position and becomes an accidental directional bettor, which is exactly what it must not be.
- **Quote fading / pulling around information events** — how real market makers handle scheduled news (earnings announcements are the real-world equivalent of your match results): widen spreads sharply, reduce quoted size, or pull quotes entirely just before and during the event, re-entering once the new price level stabilizes. Your match schedule is *known in advance* (fixture data, Phase 6/7), which makes this dramatically more tractable than real-world news — the MM knows exactly when it's about to be at an informational disadvantage.
- **Queue position** — at a given price level, FIFO time priority (Phase 1's matching rule) means being first in the queue matters: earlier quotes fill first. This is why real MMs are latency-obsessed about *re-quoting quickly after a change* — and it's the concrete place where this phase's "HFT" character connects back to Phase 5's latency instrumentation.
- **Maker/taker distinction** — the MM should essentially always be a *maker* (resting passive quotes that others cross into), almost never a *taker* (crossing the spread itself). Its one systematic exception: unwinding a dangerously oversized inventory position may justify paying the spread to reduce risk. Knowing when that's worth it is a genuine design decision (2.4).

### 1.3 Explicitly out of scope for this research pass
Don't research options-market-making, multi-venue arbitrage, or real-world market-making regulation (quoting obligations, etc.) — single venue, single asset class, no regulator here. Don't research ML-driven fair value models — same reasoning as Phase 7's bots: simple, readable models keep every behavior debuggable, which matters *more* for the MM than any other bot since its failure modes are the most expensive.

---

## 2. Design Phase

### 2.1 Component architecture

```
MarketMakerClient  (one process/component, quoting all 20 symbols)
   ├── MarketDataListener    — subscribes to Phase 3 public feed (trades, book updates)
   ├── FixtureCalendar        — knows every match's kickoff/expected-end from Phase 6/7 fixture data
   ├── per-symbol QuoteEngine:
   │     ├── FairValueModel     — EWMA of trades + book midpoint blend
   │     ├── QuotingPolicy       — fair value + spread + inventory skew → desired bid/ask + sizes
   │     └── InventoryTracker    — current position vs. target, feeds skew
   ├── RiskManager             — global + per-symbol limits, kill switch (2.5)
   └── OrderManager            — tracks live resting orders, diffs desired vs. actual quotes,
                                  issues the minimal cancel/replace set each cycle
```

The `OrderManager` deserves emphasis because it's the piece most easily underestimated: the MM doesn't just "place quotes" — it continuously maintains up to 40 live resting orders (bid + ask × 20 symbols), and every quote update means cancelling and replacing specific existing orders. Tracking which orders are live, handling the race where an order fills *while* its cancel is in flight, and reconciling intended state against acknowledged state is a real state-machine problem — likely a third or more of this phase's total implementation effort, and the source of the subtlest bugs.

### 2.2 The quoting loop

Event-driven, reacting to the same public feed everyone sees (no privileged data — 3.3):

```
on trade or book update in symbol S:
    fair_value[S] ← update EWMA / midpoint blend
    desired_quotes[S] ← QuotingPolicy(fair_value, spread_config, inventory_skew, match_window_state)
    OrderManager.reconcile(S, desired_quotes[S])   // minimal cancels/replaces

on timer (heartbeat, e.g. every simulated minute):
    same reconcile pass for all symbols            // keeps quotes fresh even in quiet stretches
```

Quoting policy, concretely:

```
half_spread   = base_half_spread × width_multiplier(match_window_state)
skew          = skew_coefficient × (position - target_position)
bid           = round_to_tick(fair_value - half_spread - skew)
ask           = round_to_tick(fair_value + half_spread - skew)
bid_size, ask_size = f(base_size, match_window_state, remaining_inventory_headroom)
```

### 2.3 Match-window behavior — the defining strategy element of this phase

Because `FixtureCalendar` knows every information shock in advance, the MM runs an explicit state machine per symbol:

```
NORMAL          → standard spread, standard size
PRE_MATCH       (e.g. from kickoff − N minutes): widen spread 2–3×, cut size — uncertainty rising
IN_MATCH        : widest spread or quotes pulled entirely — the MM cannot know the score
                  mid-match in your current design (results arrive at full time), so it is
                  maximally exposed; quoting tight here is donating money to informed bots
POST_RESULT     (result just published): quotes stay pulled/wide until fair value has
                  re-converged — i.e. until the EWMA has absorbed several post-result trades
                  or a configured settle-time elapses — then step back toward NORMAL
```

This is the single highest-impact design element for MM profitability in your market, and it's worth stating why it's also *good for the market*: a MM that quotes tight through matches gets picked off, loses money, and (in a real firm) eventually withdraws entirely — wide-but-present quoting through uncertainty is what keeps a market functioning through news, and your simulation will visibly demonstrate that trade-off on the Phase 8 dashboard.

### 2.4 Inventory management & the taker exception

Each symbol has a `target_position` (likely zero, or a small structural long if the MM doubles as the house/IPO account — see 3.1) and a `max_position`. The skew mechanism (2.2) handles normal drift back toward target. The exception: if a position breaches a configured fraction of `max_position` (say 80%), the MM is permitted to *cross the spread* — take liquidity — to actively reduce the position, accepting a known small loss to eliminate a growing directional risk. Codify this as an explicit, logged, rare action ("inventory unwind"), not something the normal quoting loop can slide into.

### 2.5 Risk manager & kill switch

- **Per-symbol max position** — quoting on a side halts when a fill would breach it (the gateway's existing no-short check bounds the sell side already; the buy side is the MM's own limit)
- **Global max gross exposure** — Σ|position × last price| across all symbols, capping total capital at risk
- **Loss limit / kill switch** — if session P&L breaches a configured floor, the MM cancels *all* resting orders everywhere and stops quoting entirely, requiring manual (or explicitly programmed) restart. This is the single most important safety component: strategies fail, and the kill switch is what turns "a bug in the skew formula" into a bounded loss instead of an account-draining one. Build it first, test it explicitly (2.7), never special-case around it.

### 2.6 P&L accounting

The MM needs its own real-time P&L view, decomposed:
- **Realized spread P&L** — profit from completed round trips (bought at bid, later sold at ask)
- **Inventory mark-to-market** — unrealized gain/loss on current positions at last trade price
- **Adverse-selection estimate** — of trades filled shortly before a result, how much did the price move against the MM immediately after? This is measurable retroactively from the Phase 8 recording, and it's the number that tells you whether the match-window state machine (2.3) is tuned correctly.

### 2.7 Test plan (design before implementing)

- Quoting correctness: given a known fair value, inventory, and config, assert exact expected bid/ask/size outputs from `QuotingPolicy` (pure-function unit tests)
- Skew direction: build a long position via simulated fills → verify both quotes shift down; short (below target) → both shift up
- `OrderManager` reconciliation under races: order fills while its cancel is in flight → verify state reconverges correctly, no phantom orders, no double-counted position
- Match-window state machine: drive the `FixtureCalendar` through a gameweek → verify spread widening, size reduction, pull, and post-result re-entry occur at exactly the configured times
- Kill switch: force P&L past the loss limit mid-session → verify all resting orders across all symbols are cancelled and no new quotes are placed
- Inventory unwind: push a position past the unwind threshold → verify the MM takes liquidity to reduce it, logs it as an unwind, and resumes normal quoting after
- Full-season A/B (the headline test): run the same seeded Phase 7 season with and without the MM → verify with-MM shows measurably tighter average spreads, higher fill rates for the other bots, and fewer empty-book stretches

---

## 3. System-Defining Decisions

### 3.1 Inventory source: the MM is (or is seeded like) the house/underwriter account

**Recommendation — merge the MM with, or seed it identically to, Phase 6's house/IPO account.** That account already holds each club's full initial share inventory and already places the opening resting sell orders; evolving it into the full two-sided MM is the natural continuation, requires no exemption to the no-short rule, and is historically honest. Consequence to accept deliberately: the MM starts structurally long every symbol, so its `target_position` (2.4) is a declining glide path as the season's IPO inventory distributes out, not zero from day one.

### 3.2 The MM is a client — same rule as every other phase

Same order-entry gateway, same custody ledger, same public market data feed, same no-short validation. No privileged connection, no internal hooks.

### 3.3 No ground-truth access — the MM prices from public information only

Same invariant as Phase 7's bots (their belief-isolation rule applies here identically): the MM's fair value model reads public trades, public book updates, and the public fixture calendar. It never reads the synthetic world's true Elo state, and it never sees results early.

### 3.4 Risk limits are constitutive, not decorative

The kill switch and position limits (2.5) are part of the MM's definition of correct behavior, tested as first-class functionality (2.7), not added after the strategy "works." Risk controls before strategy tuning.

### 3.5 All strategy parameters live in config

Spread widths, skew coefficients, match-window multipliers and timings, position limits, unwind thresholds, loss limits — all config, no magic numbers in code. The full-season A/B test (2.7) is exactly the harness those tuning iterations run against.

---

## 4. Constraints

### 4.1 Hard constraints
- **No changes to the matching engine, gateway semantics, custody rules, or public feed** — the MM is built entirely as a client (3.2)
- **No ground-truth or early-result access** (3.3)
- **Kill switch and position limits implemented and tested before any strategy tuning begins** (3.4)

### 4.2 Soft constraints worth respecting anyway
- Log every quoting decision with its inputs (fair value, inventory, window state → resulting quotes), same discipline as Phase 7's bot decision logs
- Keep `QuotingPolicy` and `FairValueModel` as pure functions of their inputs — same purity discipline as Phase 8's projections

### 4.3 Forward-compatibility notes
- Multiple competing MMs requires nothing new structurally — instantiate a second `MarketMakerClient` with different config and its own account
- If short selling arrives for everyone later, the MM's inventory constraint (3.1) relaxes naturally — its `target_position` can then genuinely be zero

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- None. The MM is pure application code over existing infrastructure.

### 5.2 Expected resource footprint
- **Order volume is the one number that changes materially:** a quoting MM generates far more order traffic (constant cancel/replace across 40 resting orders) than all Phase 7 bots combined — plausibly the majority of all messages in the system. This is realistic and comfortably within what Phase 2 was built for.
- CPU/memory: negligible beyond that message volume.

### 5.3 Effort/time budget
- Research (Section 1): half a day to a day
- Design (Section 2): a day — the `OrderManager` state machine (2.1) and the match-window state machine (2.3) are the two components worth designing carefully on paper first
- Implementation: comparable to Phase 7 overall, but differently shaped — depth (one sophisticated participant) rather than breadth. The `OrderManager` reconciliation logic is the likely single largest and subtlest chunk

---

## 6. Success Criteria for Phase 9

You're done when:
1. The MM quotes two-sided markets continuously across all 20 symbols through a full simulated season without manual intervention
2. The seeded A/B comparison (2.7) shows measurably tighter spreads and better fill availability with the MM present
3. The match-window state machine demonstrably reduces adverse-selection losses versus a naive always-tight-quoting configuration
4. The kill switch and position limits have each been triggered in testing and behaved exactly as specified
5. Season-end P&L decomposes cleanly into spread capture, inventory mark-to-market, and adverse selection — and you can explain from the decision logs *why* each component came out the way it did
6. You can articulate the inventory-source decision (3.1) — why the house-account merger beat a shorting exemption — and what deliberately changes about it if short selling later arrives for all participants

---

## Implementation notes (as built)

- New libraries: `sim_core` gains the MM decision core (`market_maker.{hpp,cpp}` — pure, no Asio/Boost); `sim_runner`'s `SeasonSimulator` grows a `MarketMakerParticipant` that drives it as a lock-step gateway client. See `D63`–`D66`.
- **Belief isolation reshapes the adverse-selection measurement (2.6/§6.3):** because Phase 7's bots have no pre-result information edge, the MM is never picked off *before* a result — the informational disadvantage is the POST_RESULT window, when result-informed bots trade against the MM's stale EWMA fair value. Adverse-selection marks therefore cover the in-match + post-result-settling window, not a pre-kickoff window. The defended MM pulls there (zero exposure, adverse = 0); the naive always-tight MM quotes there and is measurably picked off — exactly the A/B the plan calls for.
- **Liquidity metric:** an average spread taken only over two-sided moments is a biased sample (without the MM, books are two-sided only in rare coincidentally-tight moments). The A/B uses an effective cost-to-cross that charges a fixed penalty for every one-sided/empty observation, so "the market is usually one-sided" shows up as an expensive spread.
- **Config:** `config/market_maker.json` (loaded via `load_market_maker_config`); `season_sim --mm [--mm-config path] [--mm-naive]`.
