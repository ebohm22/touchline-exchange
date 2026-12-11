# Phase 7 Build Plan — Season Simulator (Broker Bots & Synthetic World)

**Scope:** A simulation harness that runs an entire synthetic EPL season, end to end, with N autonomous broker bots trading against your real exchange (Phases 1–5) and real application layer (Phase 6) — on an accelerated clock, using a synthetic match/result generator rather than waiting on the real world. The exchange, custody ledger, and dividend engine don't know or care that they're being fed simulated data — that's the whole point.

**Definition of done:** You can run a single command that simulates a full 38-gameweek season in minutes, with a configurable number of bots trading throughout, correct dividends paid every gameweek from synthetic results, a correct final leaderboard, and — critically — organic-looking price action (movement driven by genuine disagreement between bots, not flat lines or random noise) that you can rerun deterministically from a fixed seed.

**Dependency:** Phases 1–6 complete. This phase adds two new categories of component (bots, world simulator) that behave as ordinary clients of everything you've already built — no changes to the exchange, custody, or dividend engine internals, aside from one abstraction discussed in 3.1.

---

## 1. Research Phase

### 1.1 The core theoretical concept: why markets need disagreement, not just information

Covered above — worth internalizing before designing anything, because it directly determines the shape of the bot architecture (2.2). A market where every participant has identical, perfect information about "true value" has no reason to trade — every price is already fair to everyone, so there's no side of a trade anyone would rationally take. Real markets function because participants have different information, different models, different risk tolerances, or simply different opinions. Your bots need designed-in disagreement, not just designed-in "intelligence."

### 1.2 Domain concepts to understand
- **Elo-style rating systems** — a simple, well-understood way to represent "team strength" as a single evolving number, updated after each result (winning against a strong opponent gains more rating than beating a weak one; losing to a weak opponent loses more than losing to a strong one). This is the natural backbone for both your synthetic world's true generative model *and* each bot's private belief model — same mathematical tool, used twice, for two different purposes (see 2.1 and 2.2).
- **Market maker vs. informed/noise trader taxonomy** — standard concepts in market microstructure worth knowing by name, since your archetype list (2.3) is essentially recreating this taxonomy in miniature: some bots provide liquidity without strong opinions (noise traders), some trade on a model they believe in (informed/fundamental traders), some react to price moves rather than fundamentals (momentum/technical traders).
- **Mean reversion vs. momentum** as two genuinely opposed trading philosophies — useful for making sure your archetypes (2.3) span real strategic diversity rather than variations on the same idea.

### 1.3 Technical concepts to understand
- **Seeded pseudo-random number generation**, and specifically the discipline of using *one* seeded RNG (or a well-defined tree of seeded RNGs, one per bot/component) rather than each component quietly reaching for its own unseeded random source. This is what makes an entire season's outcome — every match result, every bot decision, every price — exactly reproducible from a single seed value, which you'll want constantly once you're tuning the dividend formula (from your earlier discussion) and want to compare "before" and "after" on an identical underlying season.
- **Simulated/virtual clocks.** Your Phase 6 dividend scheduler (lock/payout timing) was designed against real wall-clock fixture times. Running a season in minutes instead of months means every time-dependent component needs to ask "what time is it" through an abstraction that can be backed by either the real system clock or a fast-forwarding simulated one — research the general pattern (an injected `Clock` interface) before touching Phase 6's scheduler code.

### 1.4 Explicitly out of scope for this research pass
Don't research machine-learning-based trading strategies — simple heuristic rules per archetype are more than sufficient, considerably more debuggable, and won't obscure whether unexpected behavior comes from your exchange/formula design versus an opaque model. Don't research realistic football statistical models in depth (e.g. proper xG models) — a simplified statistical generator (2.1) is the right level of fidelity here; this phase is about market dynamics, not football analytics realism.

---

## 2. Design Phase

### 2.1 The synthetic world simulator

A component that generates an entire season's worth of fixtures, results, and match stats, decoupled from any real data source, implementing the **same interface** your real Phase 6 dividend engine expects from live data:

```cpp
class MatchResultProvider {
public:
    virtual std::vector<Fixture> fixtures_for_gameweek(int gw) = 0;
    virtual MatchResult result_for(FixtureId) = 0;  // score + all the stats from your dividend formula
};

class SyntheticWorldSimulator : public MatchResultProvider { /* generates from Elo + randomness */ };
class LiveFootballDataProvider : public MatchResultProvider { /* Phase 6's real API integration */ };
```

This is the single most important structural decision in this phase: your dividend engine (Phase 6) is written against the `MatchResultProvider` interface, never against a concrete data source. The synthetic simulator and the real API become two interchangeable implementations — meaning every test you run against a simulated season is genuinely exercising the same dividend/custody code path that production will use, not a separate parallel implementation you'd have to trust matches the real one.

**Generative model for `SyntheticWorldSimulator`:** give each of the 20 clubs an Elo-style strength rating (seeded from last season's real performance, same data you already need for opening prices in Phase 6), simulate each match's result probabilistically from the two teams' rating differential plus home advantage plus randomness, derive the secondary stats (possession, shots, passes, cards, MOTM) from simple distributions correlated with the match outcome and rating gap (e.g. the stronger/winning team gets a higher possession draw on average, but with real variance — this is what produces your "brilliant losing performance" scenarios naturally, rather than requiring special-casing). Update each club's Elo rating after every simulated result, so strength evolves realistically across the season (a team on a genuine hot streak actually becomes stronger in the model, not just luckier).

### 2.2 The broker bot

Every bot is an ordinary client of the exchange and application layer — connects through the same order-entry gateway as a human broker, has an `Account` in the Phase 6 custody ledger, and is subject to the same no-short-selling rule. Internally, each bot has three layers, cleanly separated because each has a different job:

```cpp
class BeliefModel {
    // The bot's PRIVATE, NOISY estimate of each club's strength.
    // Deliberately NOT the same as SyntheticWorldSimulator's true Elo ratings —
    // seeded from the same last-season data, but perturbed with bot-specific
    // noise, and updated (imperfectly, with its own lag/weighting) as results come in.
public:
    double estimated_strength(Symbol club) const;
    void update_from_result(Symbol club, const MatchResult&);
};

class ValuationModel {
    // Converts a belief into a fair-value price estimate for a club's stock.
public:
    Price fair_value(Symbol club, const BeliefModel&, Price current_market_price) const;
};

class StrategyPolicy {
    // Compares fair value to current market price and risk parameters,
    // decides whether/what to trade. This is where archetypes (2.3) differ.
public:
    std::vector<OrderIntent> decide(const std::vector<ValuationOutput>&, const AccountState&);
};
```

The critical design point, restated from 1.1: `BeliefModel` must never be given access to `SyntheticWorldSimulator`'s true underlying Elo ratings — only to public information (past results, public market prices), plus its own private noise. If you ever find a bot's belief model reading the "true" simulated strength directly, that's a bug that will silently collapse your market into "everyone agrees, nobody trades" — worth adding as an explicit test (2.5).

### 2.3 Strategy archetypes — diversity through a small number of behavioral models, not 20 bespoke bots

This directly answers your feasibility question. Build perhaps 4–6 distinct `StrategyPolicy` archetypes, then instantiate multiple bots per archetype with randomized parameters (risk tolerance, noise magnitude, conviction threshold) to reach whatever total bot count you want — 20, or fewer to start:

- **Fundamentalist** — trades toward its own belief's fair value whenever the market price diverges meaningfully from it; holds long, low turnover. The closest thing to a "value investor."
- **Momentum trader** — buys clubs on a recent winning/price-rising streak, sells on a losing/falling one, regardless of its own fundamental belief. Short holding periods, reacts fast to results.
- **Contrarian** — the mirror of momentum: fades big recent price moves, betting on reversion. Provides a natural counterparty to the momentum archetype, which is good for realistic two-sided markets.
- **Noise/liquidity trader** — trades small, mostly-random quantities with weak conviction; doesn't move price much on its own but keeps the book from going dead between "real" news, mimicking the large mass of low-information retail activity real markets have.
- **Biased fan** — belief model deliberately, permanently skewed toward one or two specific clubs (irrationally overvalues them regardless of evidence) — a fun, thematically appropriate archetype specific to this project that also serves a real design purpose: guaranteed persistent disagreement on at least a few symbols, which is a reliable source of ongoing trading activity all season.
- **Fixture-aware bettor** (optional, adds nice pre-match activity) — adjusts short-term valuation ahead of each gameweek based on upcoming opponent strength differential from its own belief model, then reverts to a baseline view after the match — mimics pre-match "form and matchup" trading distinct from post-result reaction.

Start with one bot per archetype (4–6 bots total) to validate the system end-to-end (2.5), then scale to your target count by adding randomized-parameter instances of each — this is the concrete path from "is 20 feasible" to "yes, straightforwardly," without needing 20 hand-designed personalities.

### 2.4 Orchestration & the simulated clock

```
SeasonSimulator
   ├── SimulatedClock          — fast-forwardable; every time-dependent component
   │                              (Phase 6's gameweek lock/payout scheduler, any
   │                              bot logic keyed to "time until next match") reads
   │                              time through this, never through the real system clock
   ├── SyntheticWorldSimulator — MatchResultProvider implementation (2.1)
   ├── N × BrokerBot            (2.2/2.3)
   └── run_season(seed):
          for gw in 1..38:
              advance_clock_to(lock_time(gw))       // dividend engine snapshots, per Phase 6
              advance_clock_to(each fixture's kickoff/final-whistle in gw)
              for each fixture: world.result_for(fixture) → bots react (belief update, trades)
              advance_clock_to(payout_time(gw))      // dividend engine pays out, per Phase 6
          finalize_season()                          // Phase 6 season-end settlement
```

Bots should have both an event-driven reaction (respond promptly when a result lands or a dividend pays, per 2.2/2.3) *and* a periodic reassessment tick between events (e.g. re-evaluate every simulated "day") so the book doesn't go completely dead for the parts of a gameweek with no match activity — this mirrors how real markets stay liquid between news events, not just at the moment of news.

### 2.5 Test plan (design before implementing)

- Run a full season with a fixed seed twice — verify byte-for-byte identical results, prices, and final leaderboard both times (proves the reproducibility discipline from 1.3 actually held)
- Belief isolation test: assert no `BeliefModel` code path ever reads `SyntheticWorldSimulator`'s true ratings directly — a deliberate regression test for the bug flagged in 2.2
- Single-archetype sanity checks: run a season with only Fundamentalist bots — expect low volume (they broadly agree once beliefs converge to similar noisy estimates of the same public information) as a sanity check that disagreement, not just "bots exist," is what's driving activity
- Mixed-archetype run: verify materially higher trading volume and more organic-looking price movement than the single-archetype run — this is your actual validation that the design goal (2.3's diversity) is working, not just assumed
- Dividend correctness end-to-end: spot-check several gameweeks' payouts against hand-calculated expected values from the synthetic `MatchResult` data, using the formula from your earlier discussion
- Degenerate-market check: verify no symbol's book goes permanently empty (no resting liquidity at all) for an extended stretch — if this happens, it's a signal your noise/liquidity archetype isn't providing enough baseline activity

---

## 3. System-Defining Decisions

### 3.1 One `MatchResultProvider` interface, two implementations

Restated from 2.1 because it's the decision that makes this whole phase trustworthy rather than a parallel toy: the real Phase 6 dividend engine and custody ledger are written against this interface, never against "the live API" or "the synthetic generator" directly. This is what lets you say, honestly, that a simulated season is testing the real system, not a simplified stand-in for it.

### 3.2 Bots are exchange clients, not privileged internal components

Every bot submits orders through the same order-entry gateway path a human broker would, and holds a real `Account` in the custody ledger. No bot gets a backdoor into the matching engine or direct manipulation of prices — this is the same discipline Phase 6 applied to the custody ledger itself (attach as a client, don't modify the core), applied one layer further out.

### 3.3 Belief models are seeded from public data plus private noise — never from ground truth

The single most important invariant in this phase, restated as a hard rule rather than a suggestion: a `BeliefModel` may read last season's real performance data (public, available to everyone) and public match results as the season progresses, plus its own private random perturbation. It may never read `SyntheticWorldSimulator`'s internal "true" Elo state. This is what 1.1's theoretical point becomes in code — the boundary that guarantees your market has a genuine reason to have volume.

### 3.4 A single, well-defined seed tree for full reproducibility

Decide on one master seed for a season run, and derive all sub-seeds from it deterministically (one for the world simulator, one per bot) rather than letting components independently seed from system entropy. This is what makes "rerun the same season with a tweaked dividend formula and compare" (something you'll want constantly while tuning) actually valid — you're isolating the formula change as the only variable, not accidentally also changing the underlying random season.

### 3.5 Start small, scale via archetype instantiation, not bespoke design

Directly resolving your original question: don't commit to designing 20 individually-authored strategies. Build the archetype set (2.3) once, validate with a handful of bots (2.5), and scale bot count by parameterized instantiation. This is both less work and, generally, a better representation of a real market than 20 hand-crafted "personalities" would be — real markets are mostly a smaller number of behavioral patterns repeated across many participants with varied risk tolerance, not thousands of genuinely unique strategies.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **No bot may access ground-truth simulation state.** Enforced by construction (3.3) and tested explicitly (2.5) — this is the one rule in this entire phase that, if violated, silently invalidates the whole exercise.
- **No changes to the exchange, custody ledger, or dividend formula logic** beyond the clock abstraction (2.4) and the `MatchResultProvider` interface extraction (2.1/3.1) — both of which are clean, additive refactors of existing Phase 6 code, not new business logic.
- **Bots use simple heuristic strategies only** (per 1.4) — no ML models. This keeps every observed market behavior traceable to a specific, readable rule, which matters enormously when you're trying to debug "why did this price move that way."

### 4.2 Soft constraints worth respecting anyway
- Keep archetype logic (2.3) short and readable — a `StrategyPolicy` that takes more than a few minutes to explain out loud has probably drifted from "simple heuristic" toward unnecessary complexity that won't add proportionate insight.
- Log every bot's decision reasoning (not just the resulting order) during development — e.g. "Fundamentalist_3 believes ACME fair value is X, market is Y, divergence exceeds threshold, buying" — this is what makes "why did the market do that" answerable during tuning, rather than having to reverse-engineer intent from raw order flow after the fact.

### 4.3 Forward-compatibility notes
- Nothing in this phase precludes eventually pointing the real production system at `LiveFootballDataProvider` instead of `SyntheticWorldSimulator` for an actual real-time season — that swap is exactly what the interface in 2.1/3.1 was built to make trivial.
- If you later want human brokers trading alongside bots (rather than bots-only simulation runs), nothing here prevents it — humans and bots are both just "clients of the exchange" per 3.2, and can coexist in the same running system without any special-casing.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- No new external dependencies for the core simulation logic — the world simulator and bot strategies are pure computation over your existing types.
- A seeded RNG utility (standard library `<random>` with explicit seeding, per 3.4) used consistently across the world simulator and every bot.

### 5.2 Expected resource footprint
- **Trivial computationally.** 4–20 bots, each running a lightweight periodic/event-driven decision function, against an exchange already designed (Phase 2) for considerably higher client counts and order rates than a personal-project simulation will produce. This phase will not stress your system in the way Phase 5's performance work did — if anything, it's a good opportunity to casually observe your Phase 5 latency instrumentation under realistic (if modest) multi-client load.
- **Wall-clock time to run a full season** is now a deliberate design variable (the `SimulatedClock`, 2.4), not a fixed real-world constraint — tune how fast the clock advances to trade off "watch it happen in real time for a demo" against "run hundreds of seasons quickly while tuning the dividend formula."

### 5.3 Effort/time budget
- Research (Section 1): half a day — the Elo/rating model and the clock abstraction pattern are both well-established and quick to get comfortable with
- Design (Section 2): a day, most of it in the `MatchResultProvider` interface extraction (2.1) and getting the belief-isolation boundary (2.2/3.3) genuinely clean — this is the part worth the most care, since a leak here is subtle and undermines the whole phase's validity
- Implementation: the world simulator and a first archetype or two are a moderate effort; each additional archetype after the first couple is comparatively quick, since the `StrategyPolicy` interface and surrounding plumbing are already proven out — this is exactly why starting with a small validated set (3.5) before scaling bot count is the efficient path, not just a corners-cutting shortcut

---

## 6. Success Criteria for Phase 7

You're done when:
1. A full 38-gameweek season runs from a single command, completing in a small, practical amount of wall-clock time via the simulated clock
2. The same seed reliably reproduces an identical season byte-for-byte, on demand
3. Trading volume and price movement are visibly, meaningfully higher in a mixed-archetype run than a single-archetype run — proof that disagreement, not just bot presence, is driving the market
4. Dividends, custody balances, and the final leaderboard are all correct against the same Phase 6 logic that would run in production — because they're running the literal same code, not a parallel simulation-only implementation
5. You can point to the specific test (2.5) proving no bot's belief model ever reads ground-truth simulation state, and explain in one sentence why that boundary is the thing that makes the whole exercise meaningful
6. You have a clear, low-effort path (3.5) from "a handful of validated archetypes" to "20 trading bots," without having had to hand-design 20 separate strategies
