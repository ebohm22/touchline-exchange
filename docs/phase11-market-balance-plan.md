# Phase 11 Build Plan — Market Balance & Calibration

**Scope:** A retrofit against the fully-implemented Phases 1–10, targeting the specific pathology observed in production: every one of 20 clubs trending up regardless of performance, a momentum-bot-dominated leaderboard, and a fundamentalist bot holding zero positions because it can find no undervalued club anywhere. This phase introduces one new component (the zero-sum Dividend Pool, funded by a transaction fee that does double duty as trading friction), amends the dividend payout algorithm, rebalances the bot population, and — critically — establishes a measurement discipline so "is the market balanced now" has a real, testable answer rather than a visual impression from a screenshot.

**Definition of done:** A reseeded full-season run shows a genuine spread of club price performance (not all-green), a statistically meaningful positive correlation between a club's cumulative on-pitch performance and its price return, a leaderboard with real archetype diversity rather than a momentum-bot monoculture, and a dividend pool that neither depletes to zero nor grows without bound across the season — all verified against concrete metrics defined in Section 1, not eyeballed.

**Dependency:** Phases 1–10 fully implemented, per your confirmation. This phase touches Phase 6 (dividend engine, ledger, account init), Phase 7 (bot archetype mix and strategy logic), Phase 8 (two new observer panels), and Phase 9/10 (minor integration points) — Phases 1–5 remain untouched, same discipline held throughout this whole project.

---

## 1. Research Phase

### 1.1 Diagnose before treating: define the metrics that actually describe the failure

Before changing anything, define the measurements that turned "prices only go up, that feels wrong" into something you can act on and later verify against. Compute these against your existing season recording (Phase 8's `SeasonRecording` — you already have the data that produced the screenshot):

- **Breadth**: fraction of the 20 clubs finishing the season below their opening price. Currently 0/20. A healthy market doesn't need a specific target number, but 0 is a clear signal something structural, not random, is happening.
- **Performance-price correlation**: for each club, compute cumulative on-pitch performance (sum of the dividend formula's `performance_score` across the season, from your earlier formula work) and correlate it against total price return. This is the single most important number in this phase — it's a direct measure of whether the market is doing its actual job (pricing clubs based on how good they are) versus just going up uniformly regardless of merit.
- **Archetype return dispersion**: average net-worth return grouped by bot archetype. Currently momentum bots occupy the entire top of the leaderboard in a tight band — that's a monoculture outcome, and it's worth quantifying (e.g. variance of returns *within* the momentum group vs. *between* groups) so you can tell later whether rebalancing actually diversified outcomes or just reshuffled which archetype wins.
- **Fundamentalist engagement**: fraction of fundamentalist-archetype bots holding zero or near-zero positions. Currently high (visibly at least one, likely more below the fold) — this is your clearest single symptom, and the most direct measure of whether Section 1.2/2.1's fixes worked, since a market with real dispersion should always offer a value investor *something* to buy.

### 1.2 Understand why the current design guarantees only-up, mechanically

Two independent, compounding causes, worth being precise about rather than treating as one vague "too bullish" problem:
- **No selling force exists.** Without shorting, a bearish view can only be expressed as abstention, never as active downward pressure. Every price's only two available forces are "buy" and "do nothing" — there is structurally no mechanism, for any club, to push a price down based on poor performance. (You already have short selling built per Phase 10 — the gap right now is that your bot strategies from Phase 7 haven't been updated to actually *use* it. This is a strategy-logic gap, not a missing system.)
- **Dividends are unfunded new money.** Every gameweek's payouts are credited from nowhere, floored at zero on the downside but with no offsetting outflow anywhere in the system. Total system liquidity strictly increases every gameweek, forever. Combined with momentum-following bots, this is a textbook positive feedback loop: more cash chasing already-rising prices, every single cycle, with nothing pulling back.

### 1.3 Concepts to understand
- **Zero-sum vs. open economies**, as a design category. Your current dividend mechanism is an "open" system (cash enters, never structurally leaves). The fix — a shared pool that dividends draw from and fees replenish — makes it "closed": total system cash (all accounts + the pool) becomes a conserved quantity except for the one-time initial allocation, which is a much stronger and more testable invariant than what you have now.
- **Transaction cost as a dampener on trend-following.** Real markets use trading friction (fees, spreads, slippage) partly *because* it discourages exactly the rapid-fire momentum-chasing your leaderboard shows — a small fee makes "buy every uptick" strategies structurally less profitable without needing to touch anyone's strategy logic directly.
- **Controlled experimentation on a reproducible system.** You already have everything needed for this — Phase 7's seeded determinism means you can run the *exact same season* with one parameter changed and attribute any difference in the metrics from 1.1 to that one change. Treat this phase's tuning work as a series of single-variable seeded A/B runs, same discipline as Phase 5's optimize-measure-verify loop, just applied to market economics instead of latency.

### 1.4 Explicitly out of scope for this research pass
Don't research direct price-manipulation mechanisms (ex-dividend markdowns applied to the book, administrative price resets) — ruled out in Section 3.1 as inconsistent with the exchange's core design principle, not worth spending research time on. Don't research complex multi-tier fee schedules (maker/taker asymmetry, volume discounts) — a single flat fee is sufficient to test the hypothesis here; sophistication can come later if warranted.

---

## 2. Design Phase

### 2.1 Bot strategies actually use shorting (closes the Phase 7/10 integration gap)

The most direct fix for "no selling force exists": update the archetypes from Phase 7 so bearish conviction produces a real short, not just abstention.

- **Fundamentalist**: currently only buys when belief fair value exceeds market price. Extend symmetrically — when market price exceeds fair value by more than its conviction threshold, it shorts, exactly mirroring its existing buy-side logic. This one change is what should take your $0-holdings fundamentalist and turn it into an active participant finding overpriced momentum-driven names to short.
- **Contrarian**: currently fades large moves by trading toward reversion. With shorting available, "fade a big rally" becomes a real short rather than just reduced buying — this is the archetype whose entire premise (bet against extended moves) was previously structurally hobbled by having no way to bet against anything.
- **Momentum**: deliberately leave unchanged (it should keep buying rising names — that's its designed behavior and its predictability is what gives fundamentalist/contrarian bots something to trade against; the point is balancing the *population*, not eliminating this archetype's function).
- Respect Phase 10's guardrails unchanged: bots must self-check against initial margin and the per-symbol short-interest cap before submitting, same as any account.

### 2.2 The Dividend Pool (new component)

```cpp
struct DividendPool {
    Cents balance;   // system-level, not tied to any one account
};
```

**Funding sources**, both new:
1. **IPO proceeds diversion** — when the house/underwriter account (Phase 6 §2.4, merged with the Phase 9 market maker per Phase 9 §3.1) sells initial inventory, route a configured fraction of each sale's proceeds into the pool instead of the house account's own cash. This gives the pool a substantial seed balance from day one, funded by the market's own initial capital rather than external injection.
2. **Transaction fee** — a small flat fee (config, e.g. 0.1–0.3% of trade value) charged to both sides of every fill, credited to the pool. Applied at the same point Phase 6's custody ledger already processes an `AccountFill` — a small addition to existing settlement logic, not a new subsystem.
3. **Short dividend payments** (already built, per Phase 10 §2.5) — currently these debit a short holder's cash; amend the destination so that debit routes into this same pool rather than simply reducing the account's balance with the credited side unspecified. This closes the loop cleanly: within a single gameweek's settlement, short-side dividend obligations directly help fund long-side dividend payouts, which is both economically coherent and a nice, small, high-leverage change given the machinery already exists.

**Payout algorithm (amends Phase 6 §2.5):**
```
total_owed = Σ over all (account, symbol) position-snapshot rows: qty × dividend_per_share[symbol]
             // negative qty (shorts) contribute negatively here — i.e., they add to what's collected, not owed

if total_owed ≤ 0:
    // shorts collectively owe more than longs are due — net inflow to the pool, pay everyone in full
    pay every long position in full; collect every short debit in full
else if pool.balance ≥ total_owed:
    pay in full; debit pool.balance -= total_owed
else:
    // pool can't cover it — pro-rata haircut, not an exception, not unlimited payout
    ratio = pool.balance / total_owed
    pay every long position its owed amount × ratio; pool.balance = 0
    // still collect short debits in full regardless — routed into the pool for next time
```

The haircut branch is important to design in deliberately rather than let happen by accident: it guarantees the pool can never go negative, at the cost of occasionally paying out less than the formula nominally computed. This is a real, visible gameplay consequence of fee-rate/payout-rate tuning (2.4) — worth treating as a metric to watch (Section 1.1's pool-stability check), not something to silently allow.

### 2.3 Cash distribution & starting capital (lower priority, straightforward)

- **Total starting cash relative to total market cap**: compute total market cap at opening prices (Σ opening_price × total_shares across all 20 clubs, per Phase 6 §2.4) and set aggregate broker starting cash as a deliberate fraction of it (e.g. total starting cash ≈ 30–50% of opening market cap) rather than an arbitrary round number — this directly targets the "more dollars than there is share supply to absorb" imbalance flagged earlier, rather than just shrinking everyone's balance uniformly and hoping.
- **Distribution across bots**: switch from uniform starting cash to a log-normal distribution (bounded, always positive — a true normal distribution risks generating a negative starting balance in the tail, which log-normal avoids by construction) centered on the target average from above. This is purely a texture/diversity change (your "whale vs. small player" idea) — implement after the structural fixes (2.1, 2.2) are validated, since it doesn't address directionality on its own (as already discussed, this dampens rate, not direction).

### 2.4 Calibration methodology — the actual tuning loop for this phase

Reusing Phase 7's seeded determinism directly:

```
1. Fix one season seed. Run it as the baseline (you already have this — it's the screenshot).
2. Apply exactly one change (e.g., 2.1's fundamentalist shorting logic only).
3. Rerun the same seed. Recompute every metric from 1.1.
4. Compare against baseline. Did breadth improve? Did the correlation move toward positive?
   Did the fundamentalist engagement rate drop?
5. Keep the change, then repeat from step 2 with the next one (transaction fee, then pool funding,
   then archetype rebalancing, then cash distribution) — never several at once, for the same reason
   Phase 5's optimize-measure-verify loop insisted on it: a combined result tells you the bundle
   worked, not which piece did, and you lose the ability to tune each parameter independently later.
```

Recommended order, roughly matching expected impact size, largest first: shorting-aware strategies (2.1) → dividend pool + fee (2.2) → archetype population rebalance → cash distribution (2.3). Front-load the changes most likely to fix directionality; treat the later ones as refinement.

### 2.5 Observer dashboard additions (amends Phase 8)

Two new panels, both straightforward projections (Phase 8 §2.2 pattern) over the existing/extended `SeasonRecording`:
- **Pool balance over time** — a simple line chart; immediately shows whether the fee rate and payout rate are in a sustainable range, or whether the pool is trending toward permanent depletion (constant haircuts) or unbounded growth (fee rate too high relative to payouts)
- **Performance-vs-price scatter** — one point per club, cumulative performance score (x) vs. total price return (y), recomputed live as the season progresses. This turns Section 1.1's most important metric into something you can *see* update during a live run, not just compute after the fact from a recording.

### 2.6 Test plan (design before implementing)

- Pool never goes negative under any payout sequence, including an engineered scenario with unusually large simultaneous long obligations and minimal short offsets (forces the haircut branch — verify it activates correctly rather than allowing overdraft)
- Total system cash conservation: Σ(all account cash) + pool.balance stays exactly equal to (total initial allocation) at every point in a season, aside from the one-time IPO-proceeds diversion accounted for correctly — this is the zero-sum invariant, and it should be as strictly testable as Phase 6's original position-conservation invariant
- Fundamentalist shorting: engineer a club trading well above a scripted fair-value input → verify the fundamentalist bot opens a short, not just abstains
- Single-variable A/B runs (2.4) for each of the four changes, each showing a measurable, attributable shift in at least one Section 1.1 metric
- Full reseeded run after all four changes: breadth metric shows a genuine mix (not 0/20 or 20/20), performance-price correlation is positive and non-trivial, fundamentalist engagement rate has dropped substantially from baseline

---

## 3. System-Defining Decisions

### 3.1 Price is never directly manipulated — ruled out, deliberately, not just unconsidered

Restated as a hard architectural stance: no component in this phase writes to a price, sets a reference value the book must respect, or otherwise short-circuits the matching engine's role as the sole source of price. If an ex-dividend effect is ever wanted, it must emerge from bots' own valuation models rationally incorporating the pool's state or the dividend's cash effect into their fair-value estimates — never from the dividend engine or any other component touching the book directly. This preserves the single most load-bearing principle from Phase 1 (the matching engine *is* the price-setting mechanism, full stop) through an eleventh phase of changes built on top of it.

### 3.2 The economy becomes closed — this is the actual fix, not a side effect

The Dividend Pool (2.2) isn't an add-on feature, it's a reclassification of the entire system from an open economy (cash appears from nowhere every gameweek) to a closed one (cash only ever moves between accounts and the pool, aside from the one-time initial allocation). This is the change that directly addresses the root cause identified in 1.2 — not the shorting fix, which addresses the *missing selling force*, but a genuinely separate cause that needs its own genuinely separate fix.

### 3.3 The transaction fee is one mechanism serving two purposes

Deliberately merging your "add friction" and "fund dividends" recommendations into a single component rather than building two separate mechanisms — the fee that dampens momentum-chasing is the exact same fee that keeps the pool solvent. This isn't just economical to build; it's a coherent economic story (trading activity funds the dividends that trading activity's returns depend on), which is a nice property for a system that's supposed to feel like a real market.

### 3.4 Short dividend payments close the loop into the same pool

A small, high-leverage integration change: Phase 10's already-built short-pays-dividend mechanic gets its destination redirected into the Dividend Pool rather than an unspecified sink. No new mechanism required — just wiring an existing one into the new pool correctly.

### 3.5 Calibration is empirical and incremental, not a single big-bang change

Section 2.4's one-variable-at-a-time discipline is itself a decision worth stating explicitly: it would be faster to ship all four changes at once and see if the screenshot looks better, but it would leave you unable to answer "which of these actually mattered" — a question you'll want answered both for confidence in the fix and because some of these parameters (fee rate, pool funding fraction, archetype mix ratios) will need further tuning after this phase, and having isolated, attributable effects from this round is what makes that future tuning tractable instead of guesswork.

---

## 4. Amendments to Prior Phases

- **Phase 6:** dividend payout algorithm replaced with the pool-aware version (2.2); `AccountFill` processing gains a transaction fee deduction; account initialization gains the log-normal distribution option (2.3); ledger integrity invariant (§3.4) extended to the system-wide closed-economy check (2.6); house/underwriter account's IPO sale logic diverts a configured fraction of proceeds to the pool.
- **Phase 7:** fundamentalist and contrarian archetypes gain short-side logic (2.1); archetype population counts rebalanced (fewer momentum instances, more fundamentalist/contrarian/skeptic) as the final calibration step (2.4).
- **Phase 8:** two new panels (2.5) — pool balance over time, performance-vs-price scatter — both ordinary projections over the (lightly extended) `SeasonRecording`, no architectural change to the observer pattern itself.
- **Phase 9:** the market maker's own trades are subject to the same transaction fee as everyone else — verify this doesn't distort its spread-capture economics unreasonably (it shouldn't, at a small flat fee, but worth a quick check given how much traffic it generates) and doesn't need to be exempted; if it does need an exemption, that's a decision worth making consciously rather than by default.
- **Phase 10:** short dividend payment destination changed from unspecified to the Dividend Pool (3.4) — a one-line integration change against already-correct logic.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- None. Every change is application-layer logic (Phase 6/7/8/10) over existing infrastructure.

### 5.2 Expected resource footprint
- Trivial. The Dividend Pool is a single additional balance; the fee calculation is one extra arithmetic step per fill already being processed; the new observer panels are lightweight projections at the same scale as Phase 8's existing ones. Nothing in this phase approaches the performance considerations of Phase 5.

### 5.3 Effort/time budget
- Research (Section 1): a few hours to compute and interpret the diagnostic metrics against your existing recording — this is analysis of data you already have, not new data collection
- Design (Section 2): half a day — the payout haircut algorithm (2.2) and the closed-economy invariant (2.6) deserve the most careful thought, since both are the kind of accounting logic where an off-by-one in the wrong direction silently breaks the conservation guarantee you're relying on to prove the fix worked
- Implementation + calibration: the code changes themselves are individually small (this is mostly amendment, not new subsystems); the calibration loop (2.4) is the larger time investment, since it's inherently iterative — budget for running several seeded A/B rounds, not just one pass

---

## 6. Success Criteria for Phase 11

You're done when:
1. A reseeded full-season run shows genuine breadth — a real mix of clubs finishing up and down, not the current 20/20 green
2. The performance-price correlation metric (1.1) is positive and clearly non-trivial — the market is demonstrably pricing merit, not just uniformly inflating
3. The fundamentalist engagement rate has dropped substantially — value bots are finding real opportunities on both the long and short side
4. The closed-economy invariant (Σ account cash + pool balance = total initial allocation) holds exactly throughout a full season, verified programmatically
5. The Dividend Pool neither depletes to sustained zero (constant haircuts) nor grows without visible bound — sitting in a stable, sustainable range across the season
6. You can attribute each observed improvement to a specific single change from the calibration loop (2.4), not just to "the bundle of everything we changed"
