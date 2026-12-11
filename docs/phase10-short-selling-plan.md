# Phase 10 Build Plan — Short Selling & Margin

**Scope:** Lift the no-short-selling restriction across the whole system. This is a cross-cutting change, not a bolt-on: it touches the position model, the gateway's order validation, the dividend engine, season-end settlement, the Phase 7 bot archetypes, and the Phase 9 market maker — and it introduces one genuinely new subsystem, the **Margin Engine**, which monitors collateral and force-liquidates positions that can no longer support themselves. This document is structured as (a) the new machinery, and (b) explicit amendments to each affected prior phase, so it reads as a change-set against the existing plans rather than a standalone rebuild.

**Definition of done:** Any account can sell shares it doesn't hold, subject to margin requirements; short positions carry correct dividend obligations; an account whose collateral falls below maintenance level is automatically and correctly force-liquidated; the ledger invariant holds at all times with negative positions in play; and a full simulated season runs cleanly with shorting-enabled bot archetypes — including at least one observable short squeeze under engineered test conditions.

**Dependency:** Phases 1–9 complete. Almost all work lands in the Phase 6 application layer and above; the matching engine, networking, market data, and observer feed (Phases 1–5, 8) are untouched except where explicitly noted.

---

## 1. Research Phase

### 1.1 The core problem shorting introduces: unbounded downside

A long position bounds your loss at your purchase cost. A short position does not — the buy-back cost is unbounded above. Everything new in this phase exists to manage that one fact: collateral requirements bound how much risk an account can take on, maintenance monitoring detects when a position has grown beyond what its collateral supports, and forced liquidation closes it before the account's obligations exceed its ability to pay. Understand this chain — *initial margin → maintenance margin → margin call → forced liquidation* — as the standard, well-established mechanism (it's how every real brokerage works) before designing any of it.

### 1.2 Concepts to understand
- **Initial vs. maintenance margin.** Initial margin: the collateral required to *open* a short (e.g. short sale proceeds plus an additional buffer — a classic real-world formula is proceeds + 50% must be held). Maintenance margin: the lower threshold the position must stay above *while open* (e.g. equity ≥ 25–30% of current short value). The gap between the two is deliberate — it prevents a position from being liquidated the instant it opens on tiny adverse movement.
- **Marking to market.** Short exposure changes with every price tick — a short's liability is `|qty| × current_price`, not the price at which it was opened. Maintenance monitoring is therefore a continuous (or at least frequent) revaluation against live prices, not a one-time check at order entry. Your Phase 3 market data feed is exactly the price source for this.
- **Payment-in-lieu of dividends.** Real short sellers owe the dividend to the share lender. In your simplified model (no explicit borrow/lend pairing — see 3.2), the short simply pays the dividend amount into the payout pool. Understand why this is required and not optional: without it, shorting across a dividend lock is systematically free money (the post-payout price adjustment with no offsetting cost), an exploit your Phase 7 bots would find and hammer.
- **Naked shorting vs. locate/borrow.** Real markets require locating borrowable shares before shorting. Research this enough to understand what you're *choosing not to build* (3.2) — a full borrow market with lending fees is a real system with real complexity, and a simple aggregate short-interest cap achieves the same protective function at a fraction of the cost for this project.
- **Short squeezes** — the feedback loop where rising prices trigger forced short buy-ins, which push prices higher still, triggering more. Understand the mechanic well enough to (a) recognize it happening organically in your simulation and (b) engineer a deliberate test for it (2.7), because it's both the most dramatic emergent behavior shorting enables and the sharpest stress test of your margin engine's stability.

### 1.3 Explicitly out of scope for this research pass
Don't research securities-lending markets, borrow fees/rebates, or hard-to-borrow lists — the simplified model (3.2) deliberately skips the lending layer. Don't research options or other derivatives as alternative shorting mechanisms — out of scope for this system entirely.

---

## 2. Design Phase

### 2.1 Position & margin model (amends Phase 6 §2.1)

`Position.qty` becomes signed. Alongside it, the account model gains margin bookkeeping:

```cpp
struct MarginState {
    Cents  short_liability;      // Σ over short positions: |qty| × current_price  (marked to market)
    Cents  equity;               // cash + long position value − short_liability
    // Requirements, from config:
    //   initial:      opening/increasing a short requires equity ≥ (1 + initial_buffer) × resulting short_liability... 
    //   maintenance:  at all times, equity ≥ maintenance_ratio × short_liability
};
```

Concretely, with illustrative config values: opening a short requires the account's equity to cover 150% of the resulting total short liability (initial); once open, equity must stay above 30% of current short liability (maintenance), continuously marked to market. Both ratios are config (3.5), and tuning them is a real gameplay lever — tighter margins mean safer accounts but less aggressive markets.

### 2.2 Gateway validation change (amends Phase 6 §4.1)

The existing rule — reject any sell where `qty > held position` — is **replaced**, not merely deleted:

```
on sell order:
    resulting_position = current_position − qty
    if resulting_position ≥ 0:            // still net long or flat: no margin involvement
        accept (existing path, unchanged)
    else:                                   // opens or increases a short
        compute prospective short_liability at current market price
        accept only if equity ≥ (1 + initial_buffer) × prospective short_liability
```

Note what this preserves: an ordinary long-only broker's experience is completely unchanged — the margin machinery only engages when a sell would take a position negative.

### 2.3 The Margin Engine (new component)

```
MarginEngine
   ├── subscribes to: Phase 3 public market data (prices, for mark-to-market)
   │                  Phase 6 internal AccountFill stream (position changes)
   ├── maintains: MarginState per account, revalued on price/position changes
   ├── on maintenance breach:
   │      1. margin call event (logged, published to observer feed)
   │      2. grace behavior per config: immediate liquidation, or a short
   │         simulated-time window for the account to self-cure
   │      3. if unresolved → forced liquidation (2.4)
   └── LiquidationExecutor — the privileged actor (see 3.1)
```

Placement: the Margin Engine lives in the Phase 6 application layer, beside the custody ledger — it is emphatically *not* part of the exchange. The matching engine continues to know nothing about accounts, margin, or solvency; it matches orders. Solvency is an application-layer concern, enforced at the gateway (pre-trade, 2.2) and by the Margin Engine (post-trade, continuous).

### 2.4 Forced liquidation mechanics

When triggered, the `LiquidationExecutor` submits buy orders *on the breached account's behalf* to close short positions until maintenance is restored:

- **Order style:** marketable limit orders (priced aggressively enough to fill against the current book, but with a bounded worst price) rather than pure market orders — an unbounded market order into a thin book is exactly how a liquidation cascades into absurd prices; a price-bounded one fails visibly instead, which is diagnosable
- **Partial-fill handling:** liquidation proceeds incrementally — close, re-mark, re-check, continue only if still in breach — rather than dumping the entire position in one order
- **Which positions first:** simplest defensible policy — largest short liability first; config-swappable later
- **Insolvency floor:** if liquidation completes and equity is still negative (a gap through the margin — possible in fast markets), the account is marked insolvent: trading disabled, final leaderboard shows the negative net worth. Decide this now so it's a defined outcome, not an undefined state — and note it's a *feature* for the game ("going bust" is a real, meaningful failure state that makes risk-taking consequential)

### 2.5 Dividend engine amendment (amends Phase 6 §2.5)

One rule added, everything else unchanged: at the lock snapshot, negative positions are captured exactly like positive ones, and at payout, an account short `q` shares of a club whose dividend is `d` per share is **debited** `|q| × d`. The per-share dividend remains floored at zero (your original rule, intact); what's new is that a short *position* pays it rather than receives it. This closes the lock-window arbitrage identified in 1.2, restores zero-sum symmetry around dividend events, and — one edge case to handle deliberately — a dividend debit can itself push an account into maintenance breach, so the Margin Engine must re-check all shorted-symbol holders' margin states immediately after each payout run.

### 2.6 Ledger invariant (amends Phase 6 §3.4 — confirmation, not change)

The standing invariant generalizes without modification: every short sale creates equal-and-opposite position entries (seller −q, buyer +q), so **Σ(all account positions, signed) + house inventory = total shares issued** continues to hold exactly. Extend the invariant check to also assert the new margin bookkeeping is self-consistent (Σ short_liability across accounts matches Σ negative positions × current prices), but the core conservation law needs no rework — worth verifying explicitly in tests (2.7) precisely because it *should* be automatic.

### 2.7 Test plan (design before implementing)

- Gateway: sell within held position → old path, unchanged; sell beyond → accepted only with sufficient initial margin; rejected cleanly otherwise
- Mark-to-market: open a short, move the price against it via scripted trades → verify equity and short_liability track correctly tick by tick
- Maintenance breach → margin call → forced liquidation sequence fires in order, with correct incremental (close, re-check, continue) behavior
- Liquidation into a thin book: engineer an empty-ish opposite side → verify the price-bounded liquidation order fails visibly rather than filling at an absurd price
- Dividend debit: account short at lock → verify correct cash debit at payout; verify a payout-induced breach triggers an immediate margin re-check
- Lock-window arbitrage regression test: short just before lock, cover just after payout → verify net P&L ≈ price movement only, no free dividend-avoidance profit
- Invariant: full simulated season with shorting bots → signed-position conservation law holds at every check, throughout
- **Engineered short squeeze:** seed several bots with large shorts in one club, script a string of strong results for it → verify cascading margin calls and forced buy-ins occur, the price spike is visible on the Phase 8 dashboard, and — critically — the system remains stable and the ledger consistent throughout the cascade
- Insolvency: engineer a gap through the margin → verify the account lands in the defined insolvent state (2.4), not an undefined one

---

## 3. System-Defining Decisions

### 3.1 The LiquidationExecutor is a deliberately privileged actor — the first and only one

Every phase since 6 has held the rule "only the account owner submits orders for their account." Forced liquidation necessarily breaks it. **Decision: break it explicitly and narrowly** — the `LiquidationExecutor` is the single component with this power, it acts only on Margin Engine breach triggers, every action it takes is logged and published to the Phase 8 observer feed as a distinct, visible event type, and it submits through the same gateway as everyone else (privileged in *authority*, not in *access path*). Keeping the exception this narrow and this auditable is what stops "we broke the rule once, for good reason" from eroding into a codebase where anything can trade anyone's account.

### 3.2 Naked shorting with an aggregate cap — no borrow/lend market

**Decision:** skip the locate/borrow layer entirely. Shorts are simply negative positions, with one protective control: a per-symbol cap on total short interest (e.g. Σ|short positions| ≤ 40% of that club's total shares, config). This delivers the protective function a borrow market provides (bounding how crowded a short can get, keeping squeezes finite) at a tiny fraction of the complexity — a full lending market with fees and recalls is a legitimate *future* project (4.3), not a prerequisite. The cap is checked at the gateway alongside initial margin (2.2).

### 3.3 Shorts pay dividends — payment-in-lieu is mandatory, not optional

Restated from 2.5 as a headline decision because it interacts with a rule you set earlier: **dividend per share remains never-negative (your rule, unchanged); short positions pay it rather than receive it (new, required).** Without this, the lock-window arbitrage (1.2) makes shorting around gameweeks systematically free — your own Phase 7 fundamentalist bots would discover the pattern via P&L even without being designed to, and the market's integrity around dividend events would quietly collapse.

### 3.4 Margin enforcement is application-layer, never exchange-layer

The matching engine and everything in Phases 1–5 remain totally ignorant of margin, solvency, and account identity — same boundary discipline as every prior phase. Solvency is enforced pre-trade at the gateway (2.2) and continuously by the Margin Engine (2.3). If any design pressure ever suggests the matching engine should "check margin before matching," that's the same category error as the Phase 6 temptation to put custody inside the engine — resist it identically.

### 3.5 All margin parameters are config

Initial buffer, maintenance ratio, short-interest cap, grace-window behavior, liquidation aggressiveness — all config, same rationale as the dividend formula and MM parameters. These are gameplay-tuning levers as much as risk parameters: tight margins produce a cautious market, loose ones produce a dramatic, squeeze-prone one, and you'll want to run seeded A/B seasons (Phase 7's reproducibility, again) to find the game feel you want.

---

## 4. Amendments to Prior Phases (the change-set, phase by phase)

- **Phases 1–5: no changes.** The matching engine, concurrency layer, market data feed, trading UI, and performance harness are untouched. (The Phase 4 UI *may* optionally learn to display negative positions and margin status — cosmetic, not structural.)
- **Phase 6:** position model signed (2.1); gateway sell validation replaced (2.2); dividend engine pays-in-lieu rule (2.5); invariant check extended (2.6); Margin Engine + LiquidationExecutor added as new components in this layer (2.3–2.4); season-end settlement handles negative positions naturally (net worth formula already subtracts them — verify, don't rebuild). Relegation delisting cash-settles shorts at final price — shorts pay, symmetric with longs receiving.
- **Phase 7:** bot archetypes gain a genuinely new dimension — the fundamentalist can now *short* clubs it believes overvalued (previously it could only abstain), the contrarian can fade rallies with real positions, and a new archetype becomes possible: the **short-biased skeptic** (mirror of the biased fan — systematically undervalues one or two clubs). Bots also need minimal margin-awareness: at least "don't open shorts that immediately breach initial margin," or they'll spam rejected orders. Belief-isolation and client-discipline rules apply unchanged.
- **Phase 8:** two new event types flow into the season recording and dashboard — margin calls and forced liquidations (published per 3.1) — plus, optionally, a short-interest-per-club panel, which is exactly the view that makes an emerging squeeze visible *before* it pops. No structural changes; the event-log architecture absorbs new event types by design.
- **Phase 9:** the MM's inventory constraint (its Phase 9 §3.1 decision) relaxes as anticipated by that phase's forward-compatibility note — it can now quote asks beyond held inventory, its `target_position` can genuinely be zero, and the house-account merger becomes a choice rather than a necessity. Its RiskManager gains margin-awareness (its own short exposure now has maintenance requirements like anyone else's). One new tactical consideration worth adding to its match-window logic: forced-liquidation cascades (squeezes) are moments of extreme one-sided flow — the MM should treat a detected cascade like an in-match window (widen/pull), not an opportunity to quote tight into a buzzsaw.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- None. Pure application-layer C++ over existing infrastructure.

### 5.2 Expected resource footprint
- The Margin Engine's mark-to-market loop is the only new continuous computation: revaluing every account's short liability on price updates. At this scale (≤ a few dozen accounts, 20 symbols) this is trivial arithmetic per tick — no measurable footprint. An event-driven implementation (recompute only accounts holding the symbol that just traded) keeps it negligible even if account counts grow.
- Liquidation events add modest order traffic, and only episodically.

### 5.3 Effort/time budget
- Research (Section 1): half a day — the margin-mechanics chain (1.1–1.2) is well-documented, standard material
- Design (Section 2): a day, with the liquidation mechanics (2.4) and the dividend interaction (2.5) deserving the most care — both have edge cases (thin-book liquidation, payout-induced breaches) that are much cheaper to enumerate on paper than to discover in a broken season run
- Implementation: comparable to a mid-sized phase — the Margin Engine itself is moderate, the gateway change is small, the prior-phase amendments (Section 4) are individually small but numerous; budget dedicated time for the engineered-squeeze test (2.7), which is the closest thing this project has to a whole-system stress test and will likely surface integration issues nothing else does

---

## 6. Success Criteria for Phase 10

You're done when:
1. Long-only brokers' experience is provably unchanged — the entire margin apparatus is invisible until an account actually goes short
2. The full chain — initial margin at entry, continuous mark-to-market, margin call, incremental forced liquidation, insolvency floor — fires correctly in tests, in order, with every step visible in the observer feed
3. The lock-window arbitrage regression test (2.7) passes: shorting across a dividend event carries its correct cost
4. The signed-position conservation invariant holds through a full shorting-enabled simulated season
5. The engineered short squeeze produces a visible, stable, ledger-consistent cascade on the Phase 8 dashboard — dramatic in the market, boring in the infrastructure
6. You can explain why the LiquidationExecutor's privilege is acceptable where every other component's would not be — and what specific properties (narrow trigger, full audit visibility, same access path) keep that exception contained
