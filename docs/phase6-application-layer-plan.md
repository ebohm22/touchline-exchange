# Phase 6 Build Plan — Application Layer: Brokerage, Custody & Corporate Actions
### (The Fantasy EPL Exchange)

**Scope:** A new layer sitting entirely *above* Phases 1–5, turning the generic exchange into the specific product: 20 listed clubs, broker accounts with cash, share custody, gameweek-cycle dividends tied to match performance, and end-of-season settlement with relegation/promotion. This phase adds no changes to the matching engine, the concurrency/networking layer, or the public market data feed — everything here is a well-behaved *client* of what you've already built, exactly like Phase 4's UI was.

**Definition of done:** A broker can sign up, receive starting cash, buy and sell shares of any of the 20 club symbols through the existing order-entry path, see their cash and share positions update correctly and automatically from their own fills, receive a correctly-computed, non-negative dividend for each gameweek based on the record-date snapshot of their holdings, and see an accurate net-worth leaderboard at any time — with the whole system correctly handling one full season's relegation/promotion cycle at the end.

**Dependency:** Phases 1–5 complete and correctness-tested. This phase also requires one deliberate, small extension to the Phase 2/4 order-entry gateway (Section 3.1) — everything else is new, additive components.

---

## 1. Research Phase

### 1.1 Domain concepts to understand
- **Custody / clearing, as a concept distinct from matching.** A real exchange matches orders; a separate clearing/custody function (in the real world, something like the DTCC, mentioned back in the very first breakdown) tracks who actually owns what and settles cash and shares after a trade. You are building that second function from scratch — understand it as its own real discipline, not an afterthought bolted onto the exchange.
- **Double-entry bookkeeping basics.** Every trade is two simultaneous, opposite movements: buyer's cash decreases and share position increases; seller's cash increases and share position decreases, by matching amounts. Understanding this as an invariant (not just "update two numbers") is what lets you build integrity checks later (Section 3.4) that catch bugs early rather than silently corrupting balances.
- **Ex-dividend / record date mechanics.** You've already decided the shape of this (locked an hour before the gameweek's first match, paid a day after the last) — the research task is understanding *why* real markets do this: it prevents someone buying shares purely to capture a dividend seconds before eligibility closes, then selling immediately after. Your design already has this protection built in by construction — good instinct.
- **Corporate actions**, as the general category dividends belong to (also includes things like stock splits, buybacks, delistings) — useful vocabulary for framing what this phase's "dividend engine" and "delisting on relegation" logic actually are: standard corporate-action types, not bespoke concepts you invented.

### 1.2 External data you'll need
- **Fixture and result data for the EPL 26/27 season** — kickoff times (to compute lock/payout timing per gameweek) and final scores (to compute dividends). Research available football data APIs (e.g. football-data.org and similar providers) for licensing terms, rate limits, and data shape before committing to one.
- **Stadium capacities** for all 20 clubs — mostly static, easy to source once and hardcode/config, though promoted clubs each season will need this looked up fresh (a forward-compatibility note for Section 4.3).
- **Last season's final performance data** (final league position, points, goal difference — whatever you choose for the opening-price formula in Section 2.3) — also a one-time lookup per season.

### 1.3 Technical concepts to understand
- **Idempotent event processing.** Your custody ledger consumes a stream of fills; it must process each fill exactly once, even if the connection to the gateway drops and reconnects, or the ledger process restarts. Research idempotency keys (using each fill's unique ID, derived from the exchange's own `OrderId`/sequence data, to detect and skip duplicates) before building the ledger's ingestion loop — this is a very easy thing to get subtly wrong and hard to notice until balances drift.
- **Scheduled/triggered jobs.** The lock and payout events (Section 2.5) are time-based triggers, not order-driven ones — this is a different kind of concurrency than anything in Phases 1–5 (which were all reactive to order flow). A simple timer thread checking against fixture data is enough; you don't need a full job-scheduling framework at this scale.

### 1.4 Explicitly out of scope for this research pass
Don't research short selling mechanics yet — you've explicitly deferred it. Don't research multi-season persistence patterns in depth yet (Section 4.3 flags it as a forward-compatibility note only). Don't research payment processing or real-money regulatory concerns — this is play money by design, and pulling in real-money compliance research would be solving a problem you don't have.

---

## 2. Design Phase

### 2.1 Account & position model

```cpp
struct Account {
    AccountId id;
    std::string broker_name;
    Cents cash_balance;       // integer cents, same discipline as Price in Phase 1 — never float
};

struct Position {
    AccountId account_id;
    Symbol    symbol;
    Shares    qty;            // integer, never negative once short selling is disallowed
};
```

Same rule as Phase 1's price representation applies here: cash is an integer count of the smallest unit (cents), never a float. This isn't optional carry-over — it's the same class of bug (accumulated rounding error across many trades and dividend payouts) that would be just as real here as it was in the matching engine.

### 2.2 The critical wiring: private fill attribution, not public market data

As flagged above, extend the Phase 2/4 order-entry gateway — the one component that already knows which account submitted which order — to emit an internal event whenever a fill is delivered back to a client:

```cpp
struct AccountFill {
    AccountId account_id;
    Symbol    symbol;
    Side      side;           // buy or sell, from this account's perspective
    Price     price;
    Qty       qty;
    OrderId   order_id;       // for idempotency (1.3)
};
```

This is a small, additive change to the gateway (it already has this information — it's just not currently forwarding it anywhere beyond the client's own connection) — not a change to `MatchingEngine` or the public Phase 3 feed. The **Custody Ledger** (2.3) subscribes to this internal `AccountFill` stream, one event per side per trade (so a single match produces two `AccountFill` events — one for the buyer's account, one for the seller's), and that's its *only* source of truth for position/cash updates.

### 2.3 The Custody Ledger

```cpp
class CustodyLedger {
public:
    void on_account_fill(const AccountFill& fill);   // idempotent — see 1.3
    Cents cash_balance(AccountId) const;
    Shares position(AccountId, Symbol) const;
    NetWorth net_worth(AccountId) const;              // cash + Σ(shares × last_trade_price)
private:
    std::unordered_map<AccountId, Account> accounts_;
    std::unordered_map<AccountId, std::unordered_map<Symbol, Shares>> positions_;
    std::unordered_set<OrderId> processed_fill_ids_;  // idempotency guard
};
```

On each `AccountFill`: if `side == Buy`, debit `price * qty` from cash, credit `qty` shares; if `side == Sell`, credit `price * qty` to cash, debit `qty` shares. `net_worth()` needs the current last-traded price per symbol — pull this from the same Phase 3 public market data feed your UI already consumes (this part *is* a legitimate use of the public feed, since price discovery is public by design; only counterparty identity is private).

### 2.4 Listing & IPO process

For each of the 20 clubs, at season start:
1. Compute `total_shares` from stadium capacity (Section 3.2 — likely scaled, not raw capacity)
2. Compute `opening_price` from last season's performance (Section 3.3)
3. Register the symbol with the exchange (Phase 1's `Symbol` registry)
4. **Seed a house/underwriter account** with the entire `total_shares` initial inventory for that symbol, and have it place resting sell orders at/near `opening_price` — this is a direct, natural reuse of the market-maker client concept from your earlier design discussion. The house account *is* your IPO underwriter: brokers' first purchases are literally buying from this seeded inventory, exactly like a real IPO allocation, and it falls out of infrastructure you'd already planned to build for liquidity purposes anyway.

### 2.5 Dividend engine — gameweek cycle

Per your rules: lock one hour before the gameweek's first kickoff, pay one day after the last match concludes.

```
Timeline for gameweek N:
  T_lock   = first_kickoff(N) - 1 hour
      → CustodyLedger snapshots every account's position in every symbol as of this instant
        → stored as a separate, immutable PositionSnapshot(gameweek_id, account_id, symbol, qty)
        → note: this is deliberately NOT the live position table — a broker who sells shares
          after T_lock but before payout must still receive the dividend they were entitled to
          at lock time; the snapshot exists precisely so payout doesn't depend on live state.

  [matches happen during the gameweek — no special handling needed, trading continues normally]

  T_payout = last_match_final_whistle(N) + 1 day
      → fetch all of gameweek N's results
      → for each symbol, compute dividend_per_share = f(that club's result(s) this gameweek),
        floored at zero (your rule #2)
      → for each PositionSnapshot row from T_lock, credit account_id's cash by
        qty × dividend_per_share
```

The dividend formula `f()` itself is a tunable design decision you'll want to iterate on (a reasonable starting point: base amount for a win, smaller for a draw, zero for a loss, plus small bonuses for goals scored/clean sheets — similar in spirit to how official fantasy football scoring works, worth looking at for inspiration) — keep it as an isolated, swappable function so you can rebalance it without touching the scheduling or payout mechanics around it.

### 2.6 Season-end settlement, relegation & promotion

Because relegation is inherently an end-of-season event, it coincides exactly with the season-end net-worth snapshot — there's no mid-season delisting complexity to build at all, which simplifies this considerably versus treating it as a separate ongoing concern:

1. At the defined season-end moment, freeze all 20 books (stop accepting new orders)
2. Compute every account's final `net_worth()` (2.3) using each symbol's final last-traded price — this is your leaderboard
3. For the 3 relegated clubs: mark their symbols delisted (no further trading); decide and document what happens to shareholders' value — **recommendation:** convert remaining held shares to cash at final traded price as part of season-end settlement, since net worth is already being calculated at that moment anyway, so this doesn't add real complexity, it's just "included in the same final valuation" rather than "excluded because delisted"
4. For the 3 promoted clubs: run the listing/IPO process (2.4) fresh next season using their newly available capacity and their (promotion-winning) prior-season performance data

### 2.7 Test plan (design before implementing)

- Single trade between two known accounts → verify both `AccountFill` events arrive, and both accounts' cash/position update correctly and oppositely
- Duplicate `AccountFill` delivery (simulate a reconnect replay) → verify the idempotency guard (2.3) prevents double-processing
- Short-sell attempt (sell qty > held position) → verify the order is rejected at submission, never reaches the ledger as a problem to clean up after the fact
- Dividend snapshot correctness: hold shares before lock, sell them after lock but before payout → verify the dividend is still paid based on the pre-sale (locked) quantity
- Dividend floor: simulate a bad result → verify dividend per share is exactly zero, never negative
- Season-end: verify net worth calculation matches manual hand-calculation for a small set of test accounts with known trades and dividends
- Ledger integrity invariant (3.4): after a batch of random simulated trades, verify Σ(all account positions in symbol X) + house account's remaining inventory in X == total_shares issued for X, for every symbol

---

## 3. System-Defining Decisions

### 3.1 Custody attaches to the private per-account fill stream, not the public market data feed

Restated because it's the single most important decision in this phase (see the framing above) — this is what lets Phase 1–3 remain completely untouched while still getting fully attributed, per-account accounting.

### 3.2 Share count: scaled capacity, not raw capacity

Using raw stadium capacity directly (e.g. 60,000+ shares for a big club) is workable but produces awkward per-share economics relative to a reasonable starting cash balance — a broker with, say, $10,000 in starting money could only ever afford a tiny, unsatisfying fraction of a single club at a realistic opening price. **Recommendation: apply a scaling divisor** (e.g. `total_shares = capacity / 50`) tuned so that a typical broker's starting cash can meaningfully buy a noticeable stake in at least a few clubs, not a fractional sliver of one. Pick the divisor by working backward from your intended starting cash amount and a target "a broker should be able to afford roughly N clubs at a meaningful stake" feel, rather than an arbitrary round number.

### 3.3 Opening price formula: keep it simple and transparent for v1

**Recommendation:** a straightforward function of last season's final league position or points total (e.g. higher points → higher opening price on a defined scale), rather than a more elaborate model. You've already noted that capacity and performance don't always correlate — that's a feature of using real data, not something to correct for by forcing a relationship between the two inputs. Let the two independent inputs (capacity-derived share count, performance-derived opening price) produce whatever total implied market cap they produce; part of the "fun" you identified is exactly that a big club with a bad season can end up an interestingly cheap/expensive stock.

### 3.4 Ledger integrity as an ongoing invariant check, not a one-time test

Beyond the test in 2.7, treat "total positions across all accounts plus house inventory equals total issued shares, for every symbol, at all times" as a standing invariant you can check on demand (e.g. a debug/admin endpoint or periodic background assertion) throughout development — the same spirit as the sanitizer discipline from Phases 1–5: catch a corrupted ledger the moment it happens, not weeks later when a leaderboard number looks obviously wrong and you have no idea which past trade caused it.

### 3.5 Dividend formula is data, not code

Keep `f()` from 2.5 driven by a small config (win/draw/loss base amounts, bonus weights) rather than hardcoded — you'll very likely want to rebalance this after watching a few real gameweeks play out, and a config change is a much lower-friction iteration loop than a code change and rebuild each time.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **No changes to `MatchingEngine` or the public Phase 3 market data protocol.** All attribution work happens at the gateway extension (3.1) and above.
- **No short selling** — enforced by rejecting any sell order where `qty > current held position`, checked at order submission (in the gateway or a thin validation layer in front of `OrderRouter`), not after the fact in the ledger.
- **Dividends floor at zero**, never negative, per your explicit rule.

### 4.2 Soft constraints worth respecting anyway
- Idempotent fill processing (2.7) isn't optional-nice-to-have — build and test it from the start, since a ledger bug that double-counts a fill on reconnect is exactly the kind of error that's invisible until balances are already wrong and hard to trace back.
- Keep the dividend engine's data ingestion (fixtures/results) isolated behind a small interface you can mock in tests — you don't want your test suite depending on a live external API being reachable and returning consistent data.

### 4.3 Forward-compatibility notes (not building now, just not precluding)
- If you later want the game to span multiple seasons with persistent accounts, the `Account`/`Position` model already supports it — carrying `cash_balance` forward and re-running the listing process (2.4) each season with fresh capacity/performance data requires no structural change, just a decision about when a "season" boundary resets things (or doesn't).
- Short selling, when you build it later, slots into the position model as allowing negative `qty` under a margin/collateral scheme — worth knowing where it would go without designing it now.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- An HTTP client capability for fetching fixture/result data (something like `cpr` or Boost.Beast's own HTTP client support, since you already depend on Beast from Phase 3) — modest addition.
- No new heavyweight infrastructure — the ledger, account registry, and dividend engine are all in-process components at this scale; there's no need for an external database given 20 symbols and a realistically small number of brokers, though a lightweight embedded store (SQLite) is a reasonable choice if you want persistence across restarts rather than pure in-memory state.

### 5.2 Expected resource footprint
- **Trivial at this scale.** 20 symbols, a personal-project-sized number of broker accounts, and gameweek-frequency (not per-trade-frequency) external API calls — this entire layer's resource consumption is dominated by "a few HTTP calls per gameweek" and some in-memory bookkeeping, not anything approaching the performance concerns of Phases 1–3.
- The scheduling/timer mechanism (1.3) is a single lightweight background check, not a heavy polling loop — checking against known fixture times every few minutes is more than sufficient precision for hour-and-day-granularity triggers.

### 5.3 Effort/time budget
- Research (Section 1): half a day to a day, mostly evaluating football data API options and understanding their data shape/rate limits
- Design (Section 2): a day — the gateway extension (2.2) and the position-snapshot mechanic (2.5) are the two places worth the most careful up-front thought, since both are easy to get subtly wrong in ways that only surface as incorrect balances later
- Implementation: comparable in size to Phase 2, since you're building a genuinely new stateful service (the ledger) with its own concurrency considerations (fills arriving while a snapshot or payout is being computed needs the same care Phase 2 gave order processing) — don't underestimate this relative to how "simple" the account/position model looks on paper

---

## 6. Success Criteria for Phase 6

You're done when:
1. A broker can sign up, trade real orders through the existing exchange, and see cash/position updates that are always correct and immediately consistent with their own trade history
2. The ledger integrity invariant (3.4) holds at all times, verified programmatically, not just "the numbers look right"
3. A full simulated gameweek cycle — lock, matches, payout — produces correct, non-negative, formula-consistent dividends distributed according to the locked snapshot, not live positions at payout time
4. A broker who sells shares between lock and payout still receives the dividend they were entitled to at lock time — the specific behavior the snapshot mechanism exists to guarantee
5. A full simulated season-end correctly produces a net-worth leaderboard, delists relegated clubs with shareholders cashed out at final price, and you can articulate exactly how promoted clubs' next-season IPO would run
6. You can explain why the custody ledger reads from the private per-account fill stream rather than the public market data feed — and why that boundary matters
