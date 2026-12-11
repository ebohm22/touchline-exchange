# Phase 1 Build Plan — Core Matching Engine

**Scope:** A single-threaded, in-memory, single-symbol-at-a-time matching engine, fully tested, with zero networking and zero UI. Everything in this phase is a library you call directly from a test harness or `main()` — not a service.

**Definition of done:** You can feed the engine a sequence of orders programmatically and get back correct trades, correct resting book state, and correct partial fills — verified by an automated test suite, not eyeballing output.

---

## 1. Research Phase

Before writing code, you want working knowledge (not mastery) of the following. Time-box this — a few hours to a couple of days, not weeks. The goal is to know enough to make good decisions in Section 2, not to become an expert before touching a keyboard.

### 1.1 Domain concepts to understand
- **Price-time priority** — the matching rule itself. Best price first; ties broken by arrival time (FIFO).
- **Order lifecycle** — new → (partially filled)* → filled / cancelled / rejected. Know all the terminal and non-terminal states.
- **Crossing the book** — what it means for an incoming order to be marketable (a buy at/above best ask, or sell at/below best bid) vs. one that simply rests.
- **Partial fills** — an order can match against multiple resting orders at multiple price levels (for a market order) or multiple orders at one level (for a limit order), and the remainder either rests or gets cancelled depending on order type.
- Read up on at minimum: limit orders, market orders, IOC (immediate-or-cancel), FOK (fill-or-kill). You don't need to implement all of these yet, but you need to understand them before designing the `Order` type so you're not bolting them on awkwardly later.

### 1.2 Technical concepts to understand
- **Fixed-point vs floating-point pricing.** This is the single most important thing to get right before you write any code — see Section 3.1. Spend real time understanding why financial systems never use `double` for price.
- **`std::map` / red-black tree complexity** — O(log n) insert/erase/find, ordered iteration. Know this cold, because your first major optimization later will be replacing it, and you need a baseline to know *why*.
- **RAII and smart pointer ownership** in C++ — who owns an `Order` once it's in the book, when it gets destroyed, how cancellation interacts with that.
- Skim (don't deep-dive yet) how real systems structure this — the Liquibook source (mentioned earlier) is good for seeing a working price-time-priority book in real C++, not just pseudocode.

### 1.3 Explicitly out of scope for this research pass
Don't research concurrency, networking, FIX/ITCH protocols, or FPGA/kernel-bypass topics yet. They're real, but pulling them in now will pollute your Phase 1 design with complexity you don't need until Phase 2+. Note them as "future constraints to not paint myself into a corner on" (Section 4) and move on.

---

## 2. Design Phase

This is where most of the long-term quality of the project gets decided. Get this right and implementation is mostly mechanical; get it wrong and you'll be refactoring under pressure once concurrency/networking land on top.

### 2.1 Core data types

```
Price   — integer, not float (see 3.1)
Qty     — integer (shares are discrete)
OrderId — integer, monotonically increasing, assigned by the engine on receipt
Side    — enum { Buy, Sell }
OrderType — enum { Limit, Market } to start; extend later

struct Order {
    OrderId    id;
    Side       side;
    Price      price;     // unused/ignored for Market orders
    Qty        qty;       // remaining quantity — mutates as it fills
    Qty        original_qty;
    Timestamp  arrival_time;  // for time-priority tie-breaking
    OrderType  type;
};

struct Fill {
    OrderId resting_order_id;
    OrderId incoming_order_id;
    Price   trade_price;
    Qty     trade_qty;
};
```

Decide now: does the engine mutate `Order.qty` in place on partial fill, or does it emit immutable fill events and let qty be derived? **Recommendation: mutate in place, but always emit a `Fill` event log entry.** Mutation is simpler for the book itself; the event log gives you the audit trail and replay capability for free later, and it's far cheaper to add this discipline now than retrofit it once the book is full of state.

### 2.2 The book structure

```
std::map<Price, std::deque<Order>, std::greater<Price>>  bids;  // highest price first
std::map<Price, std::deque<Order>, std::less<Price>>     asks;  // lowest price first
```

Each price level is a FIFO queue (`deque`) — this *is* your time priority within a price level, for free, because you always insert at the back and match from the front.

**Why `std::map` and not something fancier yet:** it's correct, it's standard library (zero dependency risk), and it gives you ordered traversal (`begin()` = best price) with no custom code. You will likely replace this in Phase 5 once you've benchmarked it and have a number to beat. Don't optimize this before it's proven correct — a fast, wrong matching engine is worthless.

### 2.3 The matching algorithm (the actual hot path)

Pseudocode for a limit order:

```
function process_limit_order(incoming):
    opposite_book = (incoming.side == Buy) ? asks : bids
    fills = []

    while incoming.qty > 0 and opposite_book is not empty:
        best_level = opposite_book.first_price_level()
        if not crosses(incoming.price, best_level.price, incoming.side):
            break  // no more matches possible, rest remainder

        resting_order = best_level.front()
        trade_qty = min(incoming.qty, resting_order.qty)

        fills.append(Fill(resting_order.id, incoming.id, resting_order.price, trade_qty))

        incoming.qty -= trade_qty
        resting_order.qty -= trade_qty

        if resting_order.qty == 0:
            best_level.pop_front()
        if best_level is empty:
            opposite_book.erase(best_level)

    if incoming.qty > 0 and incoming.type == Limit:
        insert_into_book(incoming)  // rest the remainder

    return fills
```

Walk through this by hand against the test cases in Section 2.5 before writing C++. This is cheap to verify on paper and expensive to debug once it's compiled.

### 2.4 The public interface

Keep this narrow — it's the contract everything else in later phases builds on:

```cpp
class MatchingEngine {
public:
    std::vector<Fill> submit_order(Order order);
    bool cancel_order(OrderId id);
    BookSnapshot get_book_snapshot() const;  // top N levels, for later UI/market data use
};
```

Resist the urge to expose internals (the raw maps) to callers. Everything goes through `submit_order` / `cancel_order`. This matters because in Phase 2 this exact interface gets wrapped by a network handler — if the interface is clean now, that wrapping is trivial later.

### 2.5 Test plan (design this before implementing)

Write these as a checklist now; implement as Catch2/GoogleTest cases alongside the engine, not after:

- Single order rests with no match (empty opposite book)
- Two orders, exact price/qty match → full fill, both removed
- Partial fill — incoming qty smaller than resting → resting order remains with reduced qty
- Partial fill — incoming qty larger than resting → incoming sweeps multiple resting orders across one or more price levels
- Time priority — two resting orders at same price, first one inserted fills first
- Price priority — better-priced order fills before worse-priced, even if worse arrived first
- No cross — incoming limit order doesn't reach best opposite price → rests, no fill
- Cancel a resting order → confirm it's removed and doesn't get matched
- Cancel a non-existent order ID → returns false / fails gracefully, doesn't crash
- Market order with insufficient opposite-side liquidity — define and test the behavior (reject remainder? leave unfilled and discard? — pick one, document it)

If you can't yet state the expected output of all ten by hand, you're not ready to write the matching loop — go back to 2.3.

---

## 3. System-Defining Decisions

These are the choices that are expensive to reverse once Phase 2+ are built on top. Get these right now.

### 3.1 Price representation: integer ticks, never floating point

This is the most important decision in the whole phase. `double` cannot represent `0.1` exactly in binary — comparing prices with `==`, or accumulating prices across thousands of trades, will eventually produce wrong results (a trade at "10.00000000001" failing to match a resting order at "10.00"). Real exchanges never use floats for price.

**Decision: represent price as an integer number of ticks** (e.g. price in cents, or price × 10000 if you want sub-cent precision). `$100.25` becomes `10025` if your tick size is $0.01. Division/display logic converts to human-readable form only at the UI boundary — never inside the engine. Bake this in now; retrofitting it after Phase 2/3 are built on a `double` assumption is a painful rewrite.

### 3.2 Order ID generation and ownership

Decide now: who assigns `OrderId` — the caller, or the engine? **Recommendation: the engine assigns it on `submit_order`, monotonically increasing, and returns it to the caller.** This guarantees uniqueness and gives you a natural total ordering that matches arrival sequence — useful later for the audit log and for tie-breaking if timestamps ever collide.

### 3.3 Mutable order objects vs. event sourcing

Covered in 2.1 — decided as: mutate in-book state, but always emit immutable `Fill` events. This single decision is what lets you bolt on an audit trail / replay system later (Phase 5) without redesigning the engine.

### 3.4 One engine instance = one symbol

Don't build a multi-symbol engine in Phase 1, even though you'll eventually run 16 symbols. Build `MatchingEngine` to know nothing about symbols at all — it's instantiated once per symbol. This is what makes the Phase 2 sharding model (one thread per symbol, each owning its own engine instance) fall out naturally instead of requiring a redesign. Getting this boundary right now is what saves you a rewrite in Phase 2.

### 3.5 Error handling philosophy

Decide whether invalid input (negative quantity, zero price on a limit order, etc.) throws an exception, returns an error code/`std::optional`, or asserts. **Recommendation: validate at the boundary (reject with a clear error result from `submit_order`) rather than asserting/crashing** — because by Phase 2 this boundary is fed by untrusted network input, and you want that validation logic already proven out, not added under pressure later.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **No threads.** Single-threaded, single-process, synchronous calls only. Concurrency is Phase 2 — introducing it now conflates two hard problems (correctness of matching logic, and correctness of concurrent access) and makes bugs in either harder to isolate.
- **No networking, no persistence.** Everything in-memory, driven by a test harness or a simple `main()` that replays a hardcoded order sequence.
- **No multi-symbol routing.** One `MatchingEngine` instance, one symbol, full stop (see 3.4).

### 4.2 Soft constraints worth respecting anyway
- Keep the matching loop (2.3) allocation-light — avoid unnecessary copies of `Order` objects in the hot path even though you're not benchmarking yet, because bad habits here compound once you do care about performance in Phase 5.
- Keep `MatchingEngine`'s public interface (2.4) as the *only* way external code touches the book — don't let test code reach into private members, even though it's tempting for "quick" test setup. This discipline is what keeps Phase 2's network wrapper trivial.

### 4.3 Forward-compatibility constraints (don't design yourself into a corner)
You're not *building* these in Phase 1, but the design should not preclude them:
- Multiple order types beyond limit/market (IOC, FOK, iceberg) — the `OrderType` enum and the branch in 2.3 should be extendable without restructuring the core loop.
- An audit/event log consumer — the `Fill` event stream (3.3) should be something you could pipe to a file or another thread later without changing the matching loop itself.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment
- **Compiler:** any C++17-or-later compiler (GCC 9+, Clang 10+, or MSVC equivalent). C++17 gives you `std::optional`, structured bindings, and `if constexpr`, all genuinely useful here.
- **Build system:** CMake — standard, and you'll need it once you add Catch2/GoogleTest and later Boost.Asio anyway, so set it up correctly now rather than migrating off a single `g++` command later.
- **Test framework:** Catch2 (lighter weight, header-only-friendly) or GoogleTest (more features, more setup). Either is fine — pick Catch2 if you want less ceremony to get started.
- **Dependencies:** none beyond the standard library and your test framework for this phase. Don't pull in Boost yet — that's Phase 2 (Boost.Asio for networking).

### 5.2 Expected resource footprint (so you know what "normal" looks like)
- **Memory per resting order:** roughly 50–100 bytes depending on `Order` struct packing (two `int64`s for price/qty, a few smaller fields, plus `std::map`/`std::deque` node overhead). For a personal project's order book depth (hundreds to low thousands of resting orders per symbol), this is trivial — single-digit megabytes at most. Not a concern at this phase; worth knowing as a baseline before you eventually care about it.
- **Time complexity per order:** O(log n) for the price-level lookup/insert (map operations) + O(1) amortized for the FIFO operations within a level, where n = number of distinct price levels. For realistic personal-project order flow, this is effectively instant — microseconds in practice, even unoptimized, because n stays small.
- **No GC, no background threads, no I/O** — the entire Phase 1 footprint is CPU + a small amount of heap, all synchronous. There is nothing here that should strain a development laptop even slightly; if you see noticeable slowness in Phase 1, the bug is almost certainly logical (e.g. an infinite loop in the matching logic from a missing `break`), not a resource limit.

### 5.3 Effort/time budget (rough, for personal-project pacing)
- Research (Section 1): a few hours to a day
- Design (Section 2), including writing out the test plan by hand: half a day to a day
- Implementation: the core engine itself is genuinely a few hundred lines of C++ — expect several focused sessions, with most of the time going into getting the test suite (2.5) fully green, not into raw line count
- This phase is intentionally the slowest per line of code in the whole project, because every shortcut here gets paid for with interest in Phase 2+

---

## 6. Success Criteria for Phase 1

You're done — and ready to move to Phase 2 — when:
1. All test cases in Section 2.5 pass, including the tie-breaking and partial-fill edge cases
2. You can hand-trace any single trade through the code and explain in plain language why it matched the way it did (price priority vs. time priority vs. no-cross)
3. `Price` is an integer type everywhere, with zero floating-point arithmetic anywhere in the engine
4. The public interface (2.4) is the only way test code or `main()` touches the engine — no reaching into internals
5. You could explain to someone else why `MatchingEngine` knows nothing about symbols, threads, or the network — and why that boundary matters for what comes next
