# Phase 8 Build Plan — Simulator Visualizer (Season Observer Dashboard)

**Scope:** A read-only, spectator-facing dashboard that shows everything happening across the entire simulated season — every trade (not just one broker's), the full leaderboard, every bot's holdings, every match result, every dividend payout — either watching live as Phase 7's simulator runs, or scrubbing back through a completed season's history. This phase adds one new backend capability (an "observer" data feed with full visibility) and one new frontend application (the dashboard itself); it changes nothing about how the exchange, custody ledger, or dividend engine actually work.

**Definition of done:** You can point the dashboard at either a currently-running simulated season or a completed, recorded one, and in both cases see a correct, consistent leaderboard, trade tape, holdings matrix, results table, and dividend history — with a scrub control that lets you move to any point in a completed season's timeline and see exactly the state that existed at that moment.

**Dependency:** Phases 1–7 complete, in particular Phase 7's `SeasonSimulator` and the event-emitting components from Phases 1, 3, and 6 (fills, market data, `AccountFill`/dividend events). This phase's main new backend work is unifying those into one recording (2.1) and adding the observer access path (3.1) — everything else is a pure frontend consumer, same conceptual role as Phase 4.

---

## 1. Research Phase

### 1.1 The core pattern: event sourcing / reconstructing state by replay

You've already been doing pieces of this — Phase 1's `Fill` event log, Phase 5's replay-for-benchmarking — without necessarily naming it. The general pattern (sometimes called event sourcing) is: don't store *current state* as the primary source of truth, store the *ordered sequence of events that produced it*, and derive any state you need — current, or as of any past moment — by replaying events up to that point. Understand this as a deliberate technique before designing 2.1/2.2, because the entire value of this phase's architecture rests on applying it consistently, not partially.

### 1.2 Domain concepts to understand
- **The privacy boundary you're deliberately crossing, and why it's fine here.** Phase 6 built a private-fill-stream / public-market-data split specifically to mirror real brokerage confidentiality. A spectator/admin dashboard for *your own simulation* has no such confidentiality requirement — you built the bots, you own all the data, "seeing everyone's trades" is the entire point of a season-story visualizer. The research task isn't "should this be allowed" (it should), it's "how do I add this access path without weakening the real per-broker privacy model for actual future human brokers" — see 3.1.
- **Projections / derived views.** A leaderboard, a holdings matrix, a price history chart — none of these are stored directly; each is a *projection* (a pure function) computed from the underlying event log. Get comfortable with this as a mental model: the dashboard's panels are views, not independent data stores.

### 1.3 Technical concepts to understand
- **A lightweight charting library**, since — unlike Phase 4, where a price chart was explicitly cut as a nice-to-have — visualization *is* this phase's actual product. Chart.js (already scoped as the natural lightweight option back in Phase 4's research) is worth settling on now rather than re-evaluating options.
- **Efficient re-rendering under high event volume.** A full season, even with a modest bot count, can produce thousands of events. Research basic throttling/batching patterns (e.g. re-render at most every N milliseconds regardless of event arrival rate) before building the live-mode rendering loop — naive "re-render on every single event" will visibly struggle once you're tailing a fast-forwarded simulated season rather than realistic real-time trading pace.

### 1.4 Explicitly out of scope for this research pass
Don't research multi-user dashboard access control (who's allowed to view the dashboard) — this is a personal project, single-viewer, no auth needed here beyond what Phase 4 already decided against building. Don't research advanced data visualization techniques (D3-level custom visualizations) — Chart.js's standard chart types (line, bar) are sufficient for everything this phase needs.

---

## 2. Design Phase

### 2.1 The Season Recording — one unified event log

Extend Phase 1's `Fill`/audit-log concept into a single, ordered, timestamped stream covering every event type this dashboard needs to render, not just fills:

```cpp
enum class SeasonEventType { Trade, Dividend, MatchResult, GameweekBoundary };

struct SeasonEvent {
    SeasonEventType type;
    Timestamp        ts;
    uint64_t         sequence;   // global, monotonic across the whole recording

    // Trade fields (from AccountFill × 2 — buyer and seller side, Phase 6)
    std::optional<AccountId> buyer_id, seller_id;
    std::optional<Symbol>    trade_symbol;
    std::optional<Price>     trade_price;
    std::optional<Qty>       trade_qty;

    // Dividend fields (from the Phase 6 dividend engine's payout step)
    std::optional<AccountId> dividend_account_id;
    std::optional<Symbol>    dividend_symbol;
    std::optional<Cents>     dividend_amount;

    // MatchResult fields (from Phase 7's MatchResultProvider)
    std::optional<Symbol>    home_club, away_club;
    std::optional<int>       home_score, away_score;
    // ... other match stats as needed for a results table

    std::optional<int>       gameweek_number;  // for GameweekBoundary markers
};
```

This is the single most important structural decision in this phase (restated from the framing above): every one of Phases 1, 6, and 7's existing event types gets tapped and appended into this one ordered log, rather than the dashboard separately querying four different subsystems and trying to stitch a consistent timeline together itself. A `GameweekBoundary` marker event, inserted by the Phase 7 orchestrator at each gameweek transition, gives the scrub UI (2.5) natural, meaningful stopping points ("jump to gameweek 12") rather than only raw timestamps.

### 2.2 Projections — pure functions from recording to view state

```cpp
// All of these take "the recording, up to sequence/time T" and return derived state.
// None of them store anything themselves — call again with a different T, get a
// different, correct answer. This is what makes live and replay the same code path.

Leaderboard      compute_leaderboard(const SeasonRecording&, uint64_t up_to_sequence);
HoldingsMatrix   compute_holdings(const SeasonRecording&, uint64_t up_to_sequence);
PriceHistory     compute_price_history(const SeasonRecording&, Symbol, uint64_t up_to_sequence);
std::vector<SeasonEvent> trade_tape(const SeasonRecording&, uint64_t up_to_sequence, size_t last_n);
```

`up_to_sequence == latest known sequence` gives you "live" — recompute (or incrementally update) as new events arrive. Any earlier value gives you "replay at that historical moment." The dashboard never needs to know or care which one it's doing — the scrub control (2.5) just sets which sequence number to project up to.

### 2.3 The Observer feed (new backend component)

A new, explicitly-separate WebSocket endpoint that streams the `SeasonEvent` log to any connected dashboard — distinct from both Phase 3's public (anonymized) market data and Phase 6's private (single-account) fill stream:

```cpp
class ObserverFeed {
public:
    void publish(const SeasonEvent&);          // called by the SeasonRecording as events land
    void subscribe(Subscriber&);                 // dashboard connects here for the full stream
};
```

**This is a deliberately elevated-access endpoint** — it reveals every account's identity alongside their trades, which the public market data feed (Phase 3, by design) never does. Keep it clearly named and clearly separate in your codebase (a distinct listener/port from both the public and per-broker private paths) so it's never accidentally reachable by, or confused with, a real broker-facing connection if you ever extend this system to real human traders later. For a simulation-only, personal-project context this separation is about code clarity and future-proofing, not an urgent security requirement — but building the boundary in now costs little and avoids a real problem later.

### 2.4 Dashboard layout

- **Overview panel** — the leaderboard (2.2), plus a small sparkline per club (20 tiny price-history charts) for an at-a-glance "how's the market doing" view
- **Trade tape panel** — global, scrolling, filterable by symbol or by bot; each row shows time, symbol, price, qty, and (since this is the observer view) both sides' account identity
- **Club detail panel** — click a club: full price chart (Chart.js line chart from `compute_price_history`), its result history, its dividend history, and (from `compute_holdings`) who currently holds its shares and how much
- **Bot detail panel** — click a bot: net worth over time (a derived time series from `compute_leaderboard` snapshots), full current holdings, full trade history — effectively "watch one bot's whole season"
- **Gameweek panel** — jump to a specific gameweek (using `GameweekBoundary` markers from 2.1): that week's fixtures, results, and dividend payouts across all 20 clubs in one view

### 2.5 Time control — the scrub bar

A single shared piece of state — "current sequence number" — drives every panel's projection calls. Two modes, which are really just two ways of setting that one value:

```javascript
let currentSequence = LATEST;  // 'live' mode: always tracks the newest event
// or
let currentSequence = 48213;   // 'replay' mode: a fixed historical point, set by dragging the scrub bar
```

A play/pause toggle switches between "keep `currentSequence` pinned to latest as events arrive" (live) and "hold it fixed" (paused/scrubbing). A slider, positioned along the full range of `GameweekBoundary` markers, lets the user jump to any gameweek — or, at finer resolution, to any point within one. Every panel simply re-runs its projection against whatever `currentSequence` currently is; there is no separate "replay mode" code path to build and maintain.

### 2.6 Test plan (design before implementing)

- Live mode: run a short simulated season, verify the dashboard's leaderboard and trade tape update correctly and promptly as events actually occur
- Replay determinism: for a completed, recorded season, compute the leaderboard at a given sequence number twice — verify identical results both times (projections are pure functions, per 2.2 — this is the test that proves it)
- Cross-check against ground truth: at a specific historical sequence number, verify `compute_holdings` matches what the real Phase 6 custody ledger actually reported at that equivalent point in time during the original run — this is the test that proves replay isn't just internally consistent, it's *correct*
- Gameweek jump: verify jumping to gameweek N's boundary marker shows exactly that week's fixtures/results/dividends, not a neighboring week's
- Read-only enforcement: verify there is no code path anywhere in the dashboard or observer feed that can submit an order or otherwise mutate exchange/ledger state — this tool only ever reads
- Throttled rendering under load: verify the dashboard stays responsive during a fast-forwarded live simulation producing a high event rate (per 1.3's research)

---

## 3. System-Defining Decisions

### 3.1 A new, explicitly separate Observer access path — not a modification of existing channels

Restated from 2.3 as the key decision: Phase 3's public feed and Phase 6's private per-broker feed are untouched. The `ObserverFeed` is new, additive, and clearly distinct in the codebase — this preserves the integrity of the privacy model you deliberately built in Phase 6 (a real broker, if you ever add human traders alongside bots, should still only see their own fills through the normal path) while giving this simulation-specific tool the full visibility it legitimately needs for its purpose.

### 3.2 One event log, many projections — not one query per view

Restated from 2.1/2.2: every dashboard panel is a pure function over the same `SeasonRecording`, not an independent query against four different subsystems. This is what makes the live/replay unification in 2.5 possible at all — if panels pulled from different live subsystems directly, there'd be no single well-defined "state as of time T" to scrub back to.

### 3.3 Charting library: yes here, unlike Phase 4

Phase 4 deliberately deferred a price chart as a nice-to-have, reasoning that the core trading UI's job was demonstrating live mechanics, not visualization polish. That reasoning doesn't apply here — this entire phase's stated purpose is visualization. **Decision: bring in Chart.js now**, for price histories, net-worth-over-time, and sparklines. This is a deliberate, justified reversal of Phase 4's call, not an inconsistency — the two tools have different jobs.

### 3.4 Still no heavy frontend framework, but with disciplined central state

Given this dashboard has meaningfully more panels and shared state (the scrub position in 2.5 drives everything) than Phase 4's simpler live ladder+tape+form, plain vanilla JS is more borderline here than it was in Phase 4. **Recommendation: stay with plain HTML/JS (consistent with Phase 4, and this project's stated backend-first learning priorities), but enforce one discipline explicitly: a single central state object (`currentSequence`, the loaded `SeasonRecording`) with each panel as an independent render function that reads from it** — effectively a hand-rolled, minimal version of what a framework would give you, sized appropriately for this project rather than adopting React's full complexity for five-or-so panels. If the panel count or interaction complexity grows substantially beyond this phase's scope later, that's a reasonable point to revisit the framework question — not now.

### 3.5 Read-only, by hard rule

The dashboard never submits orders, never calls anything beyond `ObserverFeed`'s subscribe path. This isn't just a soft design preference — keeping this tool strictly observational is what keeps its correctness easy to reason about (2.6's read-only test exists specifically to guard this), and keeps it clearly distinct in purpose from Phase 4's trading UI.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **No changes to the matching engine, public market data protocol, or the private per-broker fill semantics.** Every addition in this phase is new and additive (the recording, the projections, the observer feed).
- **Read-only.** No order submission capability anywhere in this tool (3.5).
- **Projections must be pure functions of the recording up to a given point** — no hidden mutable state inside a projection that would make live and replay diverge in behavior.

### 4.2 Soft constraints worth respecting anyway
- Throttle live-mode re-rendering (1.3) rather than naively redrawing on every event — cheap to build in now, saves you a confusing "why does the dashboard freeze during a fast simulated gameweek" debugging session later.
- Keep `SeasonEvent` (2.1) as one flat, well-typed structure rather than several loosely related event classes — it's what makes a single ordered, sequenced log (and therefore a single scrub bar) coherent.

### 4.3 Forward-compatibility notes
- Because a completed season's `SeasonRecording` is just data, nothing prevents storing multiple recordings (e.g. seasons run with different dividend formula tunings, per your earlier formula discussion) and eventually building a comparison view across them — worth knowing this phase's design supports that naturally, even if you're not building the comparison UI now.
- If you ever want a human broker to watch this dashboard *and* trade, that's a different tool with a different access level (Phase 4's, not this one's) — worth keeping that distinction clear rather than merging the two under pressure to "just add a buy button" later.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- **Chart.js**, loaded via CDN (consistent with Phase 4's dependency-light frontend approach) — no build step required.
- No new backend dependencies — the `ObserverFeed` reuses the same Boost.Beast WebSocket infrastructure already in place since Phase 3.

### 5.2 Expected resource footprint
- **Season recording size:** even a full 38-gameweek season with active bot trading is, at personal-project scale, likely low tens of thousands of events at most — each a small, flat struct/JSON object. This comfortably fits in memory both server-side (for live serving) and client-side (for a loaded replay) — well under what a browser tab handles without any special consideration.
- **Rendering cost:** with the throttling discipline from 4.2, redraw cost is bounded regardless of underlying event rate — the visible frame rate is a deliberate setting, not a function of how fast the simulation is running.
- **No new persistent infrastructure required** for a first version — an in-memory `SeasonRecording` per run is sufficient; writing recordings to disk for later reloading (so you don't need to keep a simulation process alive to revisit a season) is a reasonable, cheap addition (flat JSON-lines file, one `SeasonEvent` per line) worth including from the start given how little it costs relative to how useful "reload a past season without rerunning it" will be.

### 5.3 Effort/time budget
- Research (Section 1): a few hours — this phase's concepts (event sourcing, projections) are things you've already been circling since Phase 1; the main new surface area is Chart.js specifics and render-throttling patterns
- Design (Section 2): half a day to a day — the recording schema (2.1) and the observer feed boundary (2.3) are worth the most careful thought, since the former is the foundation everything else projects from, and the latter is the one place this phase deliberately punches through an access boundary you built for good reasons elsewhere
- Implementation: the backend piece (recording + observer feed) is comparatively small, since it's mostly wiring existing event sources into one stream; the frontend (five panels, a chart library, a scrub control) is the larger share of this phase's effort, though still lighter than Phase 4's live trading UI since there's no order-entry path to build here at all

---

## 6. Success Criteria for Phase 8

You're done when:
1. You can watch a currently-running simulated season live, with the leaderboard, trade tape, holdings, results, and dividends all updating correctly and promptly as events occur
2. You can load a completed season's recording and scrub to any gameweek, seeing a leaderboard/holdings/price-history state that's verifiably correct for that exact historical moment (2.6's cross-check test)
3. Live mode and replay mode are demonstrably the same code path with a different `currentSequence` value — not two parallel implementations you built separately
4. The dashboard has no code path capable of submitting an order or otherwise mutating any part of the exchange or ledger state
5. You can explain why the `ObserverFeed` needed to be a new, separate access path rather than an extension of Phase 6's existing private per-broker channel — and why that separation matters even though this is a single-user personal project
