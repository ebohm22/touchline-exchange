# Decision Log — my-exchange

The reasoning behind each engineering decision, the implementation chosen, and the
result metrics. `CLAUDE.md` states the currently-binding rules tersely; this file is
the *why*. Format per the `record-decision` skill. Newest decisions may supersede
older ones (status updated, never deleted).

Phase 1 decisions were validated by a 4-lens adversarial design review (C++
ownership, matching-domain, API/forward-compat, test-adversary) + a synthesis pass
before any code was written, on 2026-07-01.

---

## D0 — Build system, language standard, toolchain

- **Status:** Decided
- **Date:** 2026-07-01
- **Context / problem:** Need a build that scales to Catch2 now and Boost.Asio in
  Phase 2, on a machine with Apple clang 21 and Homebrew but no CMake initially.
- **Decision:** CMake ≥ 3.20, **C++20**, Catch2 v3.7.1 via `FetchContent` (pinned,
  shallow). Engine target compiled strict: `-Wall -Wextra -Wpedantic -Wshadow
  -Wconversion -Werror`. `debug` / `asan` / `release` presets; ASan+UBSan behind the
  `asan` preset. CMake installed via `brew install cmake` (4.3.4).
- **Alternatives considered:** Plain `g++`/Makefile (rejected: migration cost once
  deps land — the plan calls this out). C++17 floor (adopted as *floor* but we use
  C++20: defaulted `operator==`, cleaner code, universally available in 2026).
  GoogleTest (rejected: more ceremony than Catch2 for this size). Vendored Catch2 v2
  single-header (rejected: v3 is current and GitHub is reachable here).
- **Implementation:** `CMakeLists.txt`, `tests/CMakeLists.txt`, `CMakePresets.json`.
  Warnings via an `exchange_warnings` INTERFACE target applied to the engine only, so
  fetched deps aren't held to `-Werror`.
- **Consequences:** One-command configure/build/test; sanitizer runs are a preset
  away; strict warnings catch narrowing/shadowing early. Tests get relaxed warnings so
  Catch2 macros don't trip `-Wconversion`.
- **Metrics / result:** See "Results" section.
- **Deviates from plan:** No (plan mandates CMake + Catch2/GoogleTest).

## D1 — Integer types for Price, Qty, OrderId

- **Status:** Decided
- **Date:** 2026-07-01
- **Context / problem:** The plan says "integer" but not which. `int` is 32-bit; a
  single qty near 2.1e9 or a summed sweep overflows silently (signed overflow is UB).
- **Decision:** `Price = std::int64_t`, `Qty = std::int64_t`, `OrderId =
  std::uint64_t`, as named aliases in one `types.hpp`. Signed Price/Qty so boundary
  checks (`qty>0`, `price>0`) and negative inputs are *well-defined*, not unsigned
  wraparound. `OrderId` is a pure monotonic counter (never negative, no arithmetic) →
  unsigned for max range; `0` reserved as `NO_ORDER_ID`.
- **Alternatives considered:** Unsigned `Qty` (rejected: a network `-1` wraps to a
  giant valid order and makes negative-input validation undefinable). `int`/`int32`
  (rejected: overflow/UB on realistic sizes). `int32` Price (rejected: too narrow for
  fine tick grids).
- **Implementation:** `include/exchange/types.hpp` aliases + `MAX_QTY`/`MAX_PRICE`
  (`D13`) + `NO_ORDER_ID`.
- **Consequences:** Widths change in one place. No `notional=price*qty` is computed in
  Phase 1; if ever added it must use `__int128`/checked multiply.
- **Metrics / result:** See "Results".
- **Deviates from plan:** Yes — plan §2.1 just said "integer"; we pin widths/signedness.

## D2 — Per-price-level container: `std::list`, not `std::deque`

- **Status:** Decided
- **Date:** 2026-07-01
- **Context / problem:** The plan's `std::map<Price, std::deque<Order>>` must jointly
  support O(1) FIFO match at the front **and** O(1) cancel-by-id of an arbitrary
  middle element via an externally-held handle. `std::deque` middle-erase invalidates
  **all** iterators/references/pointers (and `push_back` can move the block map), so
  any index storing a deque iterator or `Order*` dangles on the first cancel or
  partial-fill pop — a use-after-free that 2–3-order tests won't surface.
- **Decision:** Each price level is a **`std::list<Order>`**. Enqueue `push_back`,
  match `front()`, remove `pop_front()`/`erase(it)`.
- **Alternatives considered:** `std::deque` (the plan's — rejected as a correctness
  blocker: handle invalidation). `std::vector` (rejected: realloc invalidation + O(n)
  front pop).
- **Implementation:** `using Level = std::list<Order>;` in `src/matching_engine.cpp`.
- **Consequences:** Stable node addresses make cancel and in-loop references safe by
  construction. Node-alloc / cache cost is irrelevant in correctness-first Phase 1 and
  is swappable for an intrusive list / slab allocator later behind the same interface.
- **Metrics / result:** See "Results" (esp. tests #19, #20 which target this).
- **Deviates from plan:** **Yes** (plan §2.2 says `deque`).

## D3 — Cancel-by-id index

- **Status:** Decided
- **Date:** 2026-07-01
- **Context / problem:** `cancel_order(OrderId)` is public but the plan supplies no
  index → cancel would be an O(N) scan across every level.
- **Decision:** `std::unordered_map<OrderId, Locator>` where
  `Locator{ Side side; Price price; std::list<Order>::iterator it; }`. Side+Price
  locate the owning map/level; the stored list iterator does the O(1) erase. The entry
  is created when an order rests and **erased on both removal paths**: explicit cancel
  **and** the fully-filled `pop_front` in the match loop.
- **Alternatives considered:** Linear scan (rejected: O(N)). Locator without
  Side+Price (rejected: can't reach the owning map). Raw `Order*` (rejected: ownership
  ambiguity — `D4`).
- **Implementation:** `id_index_` on the engine `Impl`; `rest()`, `cancel()`, and the
  match loop maintain it.
- **Consequences:** O(1) cancel/lookup. The index is authoritative for lifetime —
  every removal must erase its entry or a later cancel double-erases / dangles.
  Monotonic ids never repeat, so a stale entry is only a dangling hazard, removed by
  erasing on both paths.
- **Metrics / result:** See "Results" (tests #13–#20).
- **Deviates from plan:** Yes — the plan implied but never specified this index.

## D4 — Store `Order` by value in the list node

- **Status:** Decided
- **Date:** 2026-07-01
- **Context / problem:** Who owns an `Order` once in the book, and how do references
  in the match loop stay valid?
- **Decision:** Store `Order` **by value** in the `std::list` node (the list is the
  single owner; the node is the stable allocation). The index holds an *iterator*, not
  an owning pointer. No `shared_ptr`/`unique_ptr<Order>`. In the loop bind
  `Order& resting = level.front();`, mutate in place, and `pop_front()` **only after**
  the reference is finished (when `resting.qty==0`). Never cache `front()` across a
  pop/erase of that node or across erasing the whole level.
- **Alternatives considered:** `Order*` in the book (rejected: dual ownership).
  `unique_ptr`/`shared_ptr<Order>` (rejected: needless indirection/refcount).
- **Implementation:** `src/matching_engine.cpp` match loop + `rest()`.
- **Consequences:** Clean RAII — destroying a level destroys its orders; cancel
  releases exactly one node. Immutable `Fill` copies (`D9`) decouple the audit stream
  from the mutable in-book `Order`, so by-value nodes don't compromise replay.
- **Metrics / result:** See "Results" (ASan run is the real proof).
- **Deviates from plan:** No (plan recommends mutate-in-place; this makes it safe).

## D5 — `submit_order` return type + `OrderRequest` vs internal `Order`

- **Status:** Decided
- **Date:** 2026-07-01
- **Context / problem:** The plan returns `std::vector<Fill>`, but §3.2 says the
  engine assigns and returns the id, and §3.5 says invalid input must be *rejected
  with a clear result*. A bare `vector<Fill>` carries none of: the assigned id, an
  accept/reject signal, or a reason — and rested-no-match / rejected / filled all look
  alike.
- **Decision:** `SubmitResult submit_order(const OrderRequest& req)`.
  - `OrderRequest{ Side side; OrderType type; Price price; Qty qty; }` — **no** id /
    original_qty / timestamp (the engine stamps those). This is the trust boundary and
    the exact DTO Phase 2 deserializes into.
  - `SubmitResult{ OrderStatus status; OrderId id; std::vector<Fill> fills;
    RejectReason reject_reason; Qty resting_qty; }`.
  - `enum class OrderStatus{ Accepted, PartiallyFilled, Filled, Rejected }`;
    `enum class RejectReason{ None, BadQty, BadPrice, BadSide, UnknownType }`.
  - Status rule: `Rejected` on bad input; else `Accepted` if 0 filled (rested, or
    market into empty book); `Filled` if fully filled; `PartiallyFilled` otherwise.
- **Alternatives considered:** `vector<Fill> submit_order(Order)` (plan's — can't
  return id/accept/reason, and a caller-supplied id collides with engine ownership).
  Throwing on bad input (rejected by §3.5). `bool` + out-params (worse for later
  serialization). **`client_tag` correlation field** was recommended by the review but
  **deferred** (`D17`) to keep the Phase-1 interface minimal.
- **Implementation:** `include/exchange/order_request.hpp`, `matching_engine.hpp`,
  `src/matching_engine.cpp`.
- **Consequences:** Clients can't forge ids/timestamps (monotonic-id invariant holds).
  `resting_qty` encodes market/partial-rest outcomes. No symbol field → symbol-agnostic
  core is type-enforced (`D12`).
- **Metrics / result:** See "Results" (tests #1, #28–#34).
- **Deviates from plan:** **Yes** (return type + request/order split).

## D6 — Trade price = maker/resting price

- **Status:** Decided · **Date:** 2026-07-01
- **Context:** Which side's price is the execution price when they cross?
- **Decision:** `trade_price = resting.price` **always**; price improvement accrues to
  the aggressor. Never the incoming price, never a midpoint.
- **Alternatives:** Aggressor price / midpoint (rejected: not how a continuous
  price-time book executes; would hand the aggressor a worse or fabricated price).
- **Implementation:** `Fill` constructed with `resting.price` in the match loop.
- **Consequences:** Matches real venue semantics; tests #10/#11 pin it explicitly.
- **Deviates from plan:** No (plan pseudocode already emits `resting_order.price`).

## D7 — Crossing predicate: direction-aware, inclusive

- **Status:** Decided · **Date:** 2026-07-01
- **Context:** Exact crossing condition, and where it's evaluated in the loop.
- **Decision:** `crosses(incoming, best_opposite)`: BUY crosses iff `price >=
  best_opposite`; SELL iff `price <= best_opposite`. Inclusive at the touch (equal
  price trades). Market orders skip the price test entirely. The loop re-reads
  `begin()`/`front()` every iteration and re-checks against the **new** best level
  after erasing an exhausted one; nothing is hoisted.
- **Alternatives:** Exclusive crossing (rejected: an order exactly at the touch is
  marketable and must trade — test #9). Hoisting best price out of the loop (rejected:
  wrong after a level is exhausted — test #12).
- **Implementation:** `crosses()` helper + match loop structure.
- **Deviates from plan:** No (makes §2.3's `crosses()` concrete).

## D8 — Market order with insufficient liquidity

- **Status:** Decided · **Date:** 2026-07-01
- **Context:** The plan explicitly defers this: "pick one behavior and document it."
- **Decision:** A market order fills as much as available, then **discards** the
  remainder — it never rests (no price to rest at). Semantics = "market == IOC priced
  at any level." Market into an empty book → zero fills, discarded, returns normally
  with `status=Accepted` (0 filled) or `Filled`/`PartiallyFilled` as appropriate,
  `resting_qty=0`. **Not** `Rejected` — an empty book is a market-state condition, not
  malformed input. The price field on a market order is **ignored, not validated**.
- **Alternatives:** Reject-whole-if-not-fully-fillable (rejected: that's FOK, a
  distinct future type). Rest the remainder (rejected: a market order has no price).
- **Implementation:** match loop skips `crosses` for market; residual not rested.
- **Consequences:** Clean seam for IOC/FOK later.
- **Deviates from plan:** No (plan asked us to choose; documented here — tests #21–#24).

## D9 — Fill / event-log shape for audit

- **Status:** Decided · **Date:** 2026-07-01
- **Context:** §3.3/§4.3 want an audit/replay stream pipeable to a file/thread later
  *without changing the match loop*.
- **Decision:** `Fill{ OrderId resting_order_id; OrderId incoming_order_id; Side
  aggressor_side; Price trade_price; Qty trade_qty; std::uint64_t sequence; }` — an
  **immutable value** (`operator==` defaulted). **One Fill per (resting, incoming)
  match** — same-price makers are never aggregated. Fills within a submit are ordered
  best-price-first then FIFO-within-level. The engine also holds a construction-time
  `std::function<void(const Fill&)> on_fill` sink (default no-op) called at the **same
  point** the fill is appended to the result vector.
- **Alternatives:** Aggregating same-price fills into one (rejected: loses per-maker
  audit granularity). Returning fills only, no sink (rejected: retrofitting a stream
  later would touch the hot loop — the thing §4.3 says to avoid).
- **Implementation:** `include/exchange/fill.hpp`; sink on `Impl`.
- **Consequences:** Audit stream and caller return are provably identical (test #35);
  fills are immutable snapshots (test #36).
- **Deviates from plan:** Yes — adds `aggressor_side`, `sequence`, and the sink seam
  beyond the plan's 4-field `Fill`.

## D10 — BookSnapshot shape + depth

- **Status:** Decided · **Date:** 2026-07-01
- **Context:** §2.4 wants "top N levels for later UI/market data."
- **Decision:** `PriceLevel{ Price price; Qty aggregate_qty; std::uint32_t
  order_count; }`; `BookSnapshot{ vector<PriceLevel> bids, asks; }`;
  `get_book_snapshot(std::size_t depth = SIZE_MAX)`. Bids highest-first, asks
  lowest-first, truncated to `depth`. **Per-level aggregation only** — no individual
  orders/ids/arrival exposed. Empty levels never appear.
- **Alternatives:** Exposing individual resting orders (rejected: leaks internals,
  violates the narrow interface). No depth param (rejected: UI/market-data want top-N).
- **Implementation:** `book_snapshot.hpp` + `snapshot()` in `src/`.
- **Deviates from plan:** Yes — concretizes the aggregated shape + depth default.

## D11 — Book invariants & empty-level erasure

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** After every op, hold (debug-assert): (1) no market order rests; (2) no
  resting `qty<=0`; (3) no empty level remains in either map (erase the key the instant
  its list empties, in both the match loop and cancel); (4) `id_index` ⇔ exactly the
  resting orders.
- **Implementation:** erase-on-empty in match loop + `cancel()`; index maintained in
  lockstep.
- **Consequences:** Snapshot never shows phantom empty levels (test #27); no stale
  index entries (tests #17, #18).
- **Deviates from plan:** No.

## D12 — Symbol / thread / network / clock ignorance

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** No symbol argument anywhere; `OrderRequest` has no symbol field.
  Single-threaded, no locks/atomics, no I/O, no `system_clock`. The narrow interface
  (+ construction `on_fill` sink) is the only way to touch the book. Symbol routing and
  any threading live in the Phase-2 handler that owns one engine per symbol.
- **Alternatives:** Multi-symbol engine (rejected: §3.4 — sharding falls out naturally
  from one-engine-per-symbol; multi-symbol now forces a Phase-2 redesign).
- **Deviates from plan:** No (this *is* §3.4/§4.1).

## D13 — Boundary validation & reject behavior

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** Validate at `submit_order` and return `SubmitResult{Rejected, reason}`
  — never `assert`/`throw`/crash, debug or release. Rules, in order: `side` a valid
  enum (`BadSide`); `type` known (`UnknownType`); `qty` in `(0, MAX_QTY]` (`BadQty`,
  covering zero/negative/adversarially-huge); for LIMIT, `price` in `(0, MAX_PRICE]`
  (`BadPrice`). MARKET price is ignored. On rejection the book is unchanged, zero
  fills, `id = NO_ORDER_ID`.
- **Open placeholder:** `MAX_QTY = 1e9`, `MAX_PRICE = 1e12` (ticks) are documented
  sane defaults, **not** venue-real — confirm with product before hard requirements.
- **Alternatives:** Assert/throw (rejected by §3.5 — Phase 2 feeds untrusted input).
- **Implementation:** `validate()` in `src/`; `MAX_*` in `types.hpp`.
- **Deviates from plan:** No (this *is* §3.5, made concrete).

## D14 — Time priority: list FIFO + monotonic id, no wall clock

- **Status:** Decided · **Date:** 2026-07-01
- **Context:** The plan's `Order` has an `arrival_time Timestamp`. Is it needed?
- **Decision:** Time priority = (a) list FIFO within a level (push_back / match-front)
  + (b) the monotonic engine-assigned `OrderId` as the deterministic secondary
  tiebreak. **No wall-clock timestamp** is stored or read in the engine. A resting
  remainder keeps its original arrival position. If audit ever needs real time, inject
  a clock at the boundary — never call `system_clock::now()` in the core.
- **Alternatives:** Storing `system_clock` timestamps (rejected: non-deterministic
  tests, ties on coarse clocks, and it's redundant — FIFO + id already total-order
  arrivals). Using arrival as an active sort key (rejected: defeats O(1) list FIFO).
- **Implementation:** internal `Order` has no timestamp; ordering is structural.
- **Deviates from plan:** Yes — drops the `Timestamp` field.

## D15 — Self-trade prevention out of scope

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** No STP in Phase 1. Per `D17`, the `owner`/account forward hook is
  **also deferred** (not added speculatively) — STP will introduce it together with the
  actual logic in a later phase.
- **Alternatives:** Add an unused `owner` field now (rejected: YAGNI; `OrderRequest`
  is an internal type, cheap to extend when STP is scoped).
- **Deviates from plan:** Yes (plan is silent on STP; explicitly scoping it out).

## D16 — Rejected orders don't consume an OrderId

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** The monotonic id counter advances only for **accepted** orders;
  successive accepted ids are contiguous. A rejected result carries `id =
  NO_ORDER_ID (0)`.
- **Implementation:** `next_id_` incremented only after validation passes.
- **Deviates from plan:** Yes — plan didn't address id consumption on reject (test #29).

## D17 — Deferred forward hooks (YAGNI, not precluded)

- **Status:** Decided · **Date:** 2026-07-01
- **Context:** The review recommended pre-adding a `client_tag`, an `owner`/account
  field, and an `available_qty_against` dry-run helper as forward hooks.
- **Decision:** **Defer all three.** The plan's §4.3 says the design must not
  *preclude* future features, not pre-build them. All three are internal-type or
  interface additions that are cheap to make when the feature (Phase-2 correlation,
  STP, FOK/IOC) is actually scoped, because none is a wire format yet.
- **Alternatives:** Add them now (rejected: unused surface area; contradicts the
  narrow-interface discipline in §2.4/§4.2). We keep the seams that are *free and
  loop-touching-later* — `OrderType` extensibility and the `on_fill` sink (`D9`) — but
  not speculative fields.
- **Consequences:** `OrderRequest` stays `{side, type, price, qty}`. Test #40 (dry-run
  helper) from the review is dropped from the Phase-1 suite.
- **Deviates from plan:** Yes (chooses among the plan's forward-compat options).

---

---

# Phase 2 — Concurrency & Networking

## D18 — Standalone Asio (not Boost.Asio), fetched via FetchContent

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Phase 2 needs async TCP I/O. The build plan asked us
  to choose between full Boost.Asio and standalone Asio.
- **Decision:** Standalone Asio, header-only, pinned tag `asio-1-30-2`, fetched
  the same way Catch2 is (`FetchContent`, `GIT_SHALLOW`).
- **Alternatives considered:** Full Boost — rejected: pulls in the entire
  Boost dependency tree for one header-only component we need a sliver of.
- **Implementation:** Root `CMakeLists.txt` declares `asio_standalone` as a
  hand-rolled `INTERFACE` target (`asio::asio` alias) pointing at the fetched
  `asio/include`, with `ASIO_STANDALONE`/`ASIO_NO_DEPRECATED` defined — the
  fetched tag ships no CMake config of its own.
- **Consequences:** Zero Boost footprint; if a future phase wants other Boost
  libraries, that's a separate, explicit choice.
- **Metrics / result:** Configures and links cleanly (verified via
  `cmake --preset debug`).
- **Deviates from plan:** No — this was the user's confirmed choice among the
  build plan's two explicitly offered options.

## D19 — nlohmann/json for the wire protocol

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Newline-delimited JSON (2.4) needs a JSON library.
- **Decision:** `nlohmann/json`, pinned tag `v3.11.3`, via `FetchContent`,
  using its own `nlohmann_json::nlohmann_json` CMake target.
- **Alternatives considered:** None seriously — this was the build plan's
  explicit recommendation (5.1) and the user confirmed it.
- **Implementation:** Root `CMakeLists.txt`; only
  `include/exchange/server/protocol/protocol_codec.hpp`/`.cpp` may
  `#include <nlohmann/json.hpp>` — everywhere else in `server_core` stays
  JSON-free.
- **Consequences:** n/a yet — codec not yet implemented (Phase 2 build step 6).
- **Metrics / result:** Fetches and configures cleanly.
- **Deviates from plan:** No.

## D20 — Core/server library split: `server_core` (dependency-light) vs. `server_net` (Asio + JSON)

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** The build plan calls for keeping unit tests fast and
  dependency-light while the wire/networking layer needs Asio + JSON.
- **Decision:** Two library targets. `server_core`
  (`ThreadSafeQueue`, `OrderIdAllocator`, `OutboundSink`, `SymbolEngineActor`,
  and later `OrderRouter`) depends only on `matching_engine` + `Threads`.
  `server_net` (protocol codec, `ConnectionHandler`, `ExchangeServer`, the
  registry *loader*) depends on `server_core` + Asio + nlohmann/json.
  `OrderRouter` takes an already-parsed `SymbolRegistry` value — it does no
  file/JSON I/O itself, which is what lets it live in `server_core`.
- **Alternatives considered:** One combined `exchange_server` target —
  rejected: every unit test would then pay Asio/JSON compile and link cost,
  and `matching_engine`'s zero-dependency guarantee would no longer be
  auditable by directory alone.
- **Implementation:** `src/server/CMakeLists.txt` declares both targets;
  `tests/CMakeLists.txt`'s `unit_tests` links `server_core` (Phase 1's
  existing dependency-light executable), a future `server_tests` executable
  links `server_net`.
- **Consequences:** Keeps Phase 1's "no engine behavior needs Asio" guarantee
  extended cleanly into Phase 2's plumbing layer.
- **Metrics / result:** `server_core` builds as a static library with
  `symbol_engine_actor.cpp` as its first real translation unit; `unit_tests`
  links it with no Asio/JSON in its own dependency graph.
- **Deviates from plan:** No — this is the plan's own recommended refinement
  (build plan review, CMake changes section).

## D21 — Global router-owned `OrderId` allocation, with a router-id ↔ engine-id translation map inside each `SymbolEngineActor`

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Phase 1 already assigns its own monotonic `OrderId`
  per `MatchingEngine` instance (D16). Phase 2 needs ids that are unique
  *across* symbols (build plan 3.4), without modifying Phase 1. A single
  global counter and each engine's own local counter are necessarily two
  different sequences — they cannot be made numerically equal without
  changing Phase 1's assignment logic, which is off the table (build plan
  4.1, hard constraint).
- **Decision:** One global `OrderIdAllocator` (`std::atomic<uint64_t>`,
  `fetch_add`), owned by `OrderRouter`, called *before* an order is dispatched
  to its `SymbolEngineActor`. This router-assigned id is the only id ever
  exposed to a client (acks/fills/cancels all speak in router ids).
  `SymbolEngineActor` keeps a private
  `unordered_map<OrderId /*router*/, OrderId /*engine*/>` (populated when an
  order starts resting, erased on full fill or cancel) plus a
  `unordered_map<OrderId /*engine*/, RestingEntry{router_id, remaining_qty}>`
  for the reverse direction, needed to identify a fill's *resting*-side owner
  from the engine-only `Fill.resting_order_id` Phase 1 hands back.
- **Alternatives considered:** (a) Per-symbol independent id sequences —
  rejected by the build plan itself (loses global uniqueness, complicates a
  future unified audit log). (b) Trying to keep router and engine ids
  numerically identical — rejected: router ids are sparse per symbol (a
  symbol only sees the router ids routed to it) while engine ids are dense
  per symbol (1, 2, 3, ...); these are fundamentally different counters and
  forcing equality would require changing Phase 1's own id assignment.
- **Implementation:** `include/exchange/server/order_id_allocator.hpp`;
  `include/exchange/server/symbol_engine_actor.hpp`/`.cpp`
  (`engine_id_by_router_id_`, `resting_by_engine_id_`).
- **Consequences:** This is the one place Phase 1's interface needed a real
  adapter rather than a workaround. `resting_by_engine_id_` also solves a
  second problem for free: Phase 1's `SubmitResult`/`Fill` carry no signal for
  "this resting order was just fully depleted" — the actor tracks each
  resting order's remaining quantity itself (seeded from
  `SubmitResult.resting_qty`, decremented by each `Fill.trade_qty` that names
  it), and calls `OutboundSink::forget_order` the instant it reaches zero.
- **Metrics / result:** `tests/server/test_symbol_engine_actor.cpp`, 6 cases,
  all green under `debug`, `asan`, and the new `tsan` preset — including a
  crossing-fill test that verifies both sides receive a fill event naming the
  *other* side's router id as `counterparty_id`.
- **Deviates from plan:** No — this is the plan's own explicitly-flagged
  design point (build plan review, §3.2's "adapter note"), implemented as
  specified.

## D22 — Unbounded `ThreadSafeQueue`, warning-only backpressure, no hard cap in Phase 2

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** A symbol's inbound queue could in principle grow
  faster than its engine thread drains it (build plan 3.3).
- **Decision:** The queue is unbounded. `SymbolEngineActor::submit()` logs a
  warning (`log_event("backpressure_warning", ...)`) once queue depth passes
  10,000 pending messages; nothing is rejected or capped.
- **Alternatives considered:** A hard cap that rejects new orders past a
  threshold — rejected: adds a rejection protocol / failure mode not asked
  for yet (the build plan explicitly defers this to a forward-compatibility
  note, not a v1 requirement).
- **Implementation:** `include/exchange/server/thread_safe_queue.hpp`
  (`size()`); `src/server/symbol_engine_actor.cpp`
  (`kQueueBackpressureWarningThreshold`).
- **Consequences:** A pathologically slow engine or a client sending
  unrealistically fast could grow memory unboundedly — acceptable for Phase
  2's stated scope (a personal-project load profile, build plan 5.2); a real
  cap is a Phase 5+ concern once measured.
- **Metrics / result:** Exercised (without crossing the threshold) by
  `tests/server/test_integration_multi_client.cpp`'s 2000-order load smoke
  test — correctness-only, not a performance benchmark, per the build plan.
- **Deviates from plan:** No — this is the plan's own explicit v1
  recommendation (build plan 3.3).

## D23 — `OutboundSink` is order-id-keyed, not session-keyed, for forward compatibility with Phase 3 fan-out

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Fills must be delivered asynchronously (build plan
  3.5), and the mechanism needs to generalize to Phase 3's "broadcast to
  every symbol subscriber" without a rewrite (build plan 4.3) — the highest-
  leverage forward-compat decision in this phase.
- **Decision:** `OutboundSink::publish_for_order(order_id, event)` resolves
  *who cares about this order* internally (today: exactly the submitter,
  via `register_order_owner`/`forget_order`). `SymbolEngineActor` always
  calls through this one method — it never knows or reasons about sessions.
  Phase 3 can extend the sink's internal resolution to a symbol-level
  subscriber list without touching `SymbolEngineActor`'s calling convention.
- **Alternatives considered:** A session-keyed `publish(session_id, event)`
  API — rejected: would require `SymbolEngineActor` to know which session(s)
  care about a given fill, pushing fan-out logic into the actor, which is
  exactly the coupling Phase 3 needs to avoid.
- **Implementation:** `include/exchange/server/outbound_sink.hpp`
  (`OutboundSink`, `RecordingOutboundSink`).
- **Consequences:** Phase 3 market-data fan-out is additive (a new
  `subscribe_to_symbol`-style method plus broader internal resolution), not a
  rewrite of the actor/sink calling convention.
- **Metrics / result:** `tests/server/test_outbound_sink.cpp` (5 cases) plus
  exercised end-to-end by every `SymbolEngineActor`/`ConnectionHandler`/
  `ExchangeServer` test. All green under `debug`/`asan`/`tsan`.
- **Deviates from plan:** No — this is the plan's own explicitly-required
  shape (build plan 3.5, 4.3).

## D24 — Symbol registry: checked-in JSON file, hard failure on missing/malformed/empty/duplicate

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** The symbol list must come from config, not be
  hardcoded (build plan 4.3), and must scale to ~20 symbols without code
  changes. The user will supply the real ~20-symbol list later; Phase 2 ships
  a mock list.
- **Decision:** `config/symbols.json` (`{"symbols": [...]}`), loaded once at
  `ExchangeServer::run()` startup by `load_symbol_registry()`. Missing file,
  malformed JSON, a missing/non-array `"symbols"`, an empty list, or
  duplicate names are all **hard failures** (throw
  `SymbolRegistryLoadError`) — not a per-request `Rejected`, since an
  unloadable registry means the process can't route anything sensibly.
- **Alternatives considered:** A second, simpler config format (plain
  text, one symbol per line) — rejected: nlohmann/json is already a hard
  dependency for the wire protocol, so a second parser/format buys nothing.
- **Implementation:** `include/exchange/server/symbol_registry.hpp`/
  `src/server/symbol_registry.cpp`; `config/symbols.json` (mock list:
  ALPHA/BETA/GAMMA/DELTA/EPSILON).
- **Consequences:** Swapping in the real ~20-symbol list later is a
  config-file edit only, not a code change (verified explicitly by a test
  that loads a 20-entry list with no hardcoded size anywhere in the loader
  or `OrderRouter`).
- **Metrics / result:** `tests/server/test_symbol_registry.cpp`, 8 cases, all
  green.
- **Deviates from plan:** No.

## D25 — Cross-thread delivery must post through the connection's own strand; shutdown must wait for that post to complete before the io_context is torn down

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** `OutboundSink::publish_for_order` fires from a
  `SymbolEngineActor` worker thread, not an Asio I/O thread — writing to a
  socket inline from that thread races the connection's own read/write loop.
  Build plan 2.5 flags this as the second correctness-defining concurrency
  boundary in the phase (after actor-queue isolation, `D21`/build plan 3.1).
- **Decision:** `ConnectionHandler::start()` registers a `DeliverFn` that
  `asio::post()`s the actual write onto the connection's own
  `asio::strand`, never writing inline from the actor thread. Symmetrically,
  `ConnectionHandler::shutdown(on_closed)` posts the close onto the same
  strand and invokes `on_closed` only once the close has actually run —
  `ExchangeServer::stop()` (and test harnesses) must **wait** for every
  handler's `on_closed` before stopping/destroying the `io_context`.
- **A concrete bug this caught:** the load-smoke test
  (`test_integration_multi_client.cpp`) hung in teardown, not the test body.
  Root cause: `acceptor_.close()` plus an already-naturally-closed client
  connection could leave the `io_context` with **zero** outstanding work
  before `stop()`'s shutdown-handshake tasks were even posted to it — with no
  explicit work guard, both I/O threads' `run()` calls could return on their
  own ("out of work") before servicing the posted shutdown task, and the
  `future.wait()` on that task's completion then blocked forever. Fixed by
  holding an `asio::executor_work_guard` for the `ExchangeServer`'s entire
  lifetime, so `run()` never returns except via an explicit `io_context_.stop()`.
- **Alternatives considered:** Writing directly to the socket from the actor
  thread with a mutex — rejected: still requires per-connection
  synchronization and doesn't compose with Asio's async model; a strand is
  the idiomatic mechanism for "many threads, one connection, no races."
- **Implementation:** `include/exchange/server/connection_handler.hpp`/`.cpp`;
  `include/exchange/server/exchange_server.hpp`/`.cpp` (`work_guard_`).
- **Consequences:** Any future addition that closes connections or stops the
  `io_context` must go through this same wait-for-completion pattern, not a
  bare `io_context_.stop()`.
- **Metrics / result:** `tests/server/test_connection_handler.cpp` (6 cases)
  and `tests/server/test_integration_multi_client.cpp` (4 cases, including
  the 2000-order load smoke test), all green under `debug`, `asan`, and
  `tsan` — `tsan` in particular confirms no data race on the socket/strand.
- **Deviates from plan:** No, but the work-guard fix was **not** anticipated
  by the plan — it's a deviation from *no prior written decision*, discovered
  during implementation and recorded here per this build's "fix root causes,
  don't silently work around them" convention.

## D26 — New `tsan` CMake preset, mandatory for every concurrency-touching test

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Phase 1's `asan` preset (Address + UndefinedBehavior
  sanitizers) does not catch data races — Phase 2 is the first phase with
  real shared-memory concurrency (per-symbol actor threads, cross-thread
  delivery).
- **Decision:** A new `tsan` preset (`EXCHANGE_TSAN` option,
  `-fsanitize=thread`), mutually exclusive with `EXCHANGE_SANITIZE`
  (enforced by a `FATAL_ERROR` guard in the root `CMakeLists.txt` — ASan/UBSan
  and TSan instrumentation cannot be linked together). Run as a mandatory
  gate for `ThreadSafeQueue`, `SymbolEngineActor`, `OrderRouter`,
  `ConnectionHandler`, and `ExchangeServer`.
- **Alternatives considered:** Relying on `asan` alone — rejected: it
  provably does not detect the race class this phase introduces.
- **Implementation:** `CMakeLists.txt` (`EXCHANGE_TSAN` option, guard,
  compile/link flags); `CMakePresets.json` (`tsan` configure/build/test
  presets); `.claude/skills/run-tests/SKILL.md` (documents when to run it).
- **Consequences:** Every concurrency-touching component in this phase (D5–D9
  build steps) was verified green under `tsan` before being marked done — no
  data races reported anywhere in the Phase 2 surface.
- **Metrics / result:** All 90 Phase 2 test cases green under `debug`,
  `asan`, and `tsan` (full suite: 90/90; `tsan` run ~23s vs. ~0.7s `debug`).
- **Deviates from plan:** No — the build plan's own "no engine behavior is
  correct until proven, and this engine's likeliest bug is memory/thread
  safety" spirit (carried over from Phase 1's `D0`) directly implies this.

## D27 — Order entry (standalone Asio) and market data (Boost.Beast) coexist as two separate `io_context` stacks in one process

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Order entry already runs on standalone Asio (`D18`).
  Boost.Beast is the natural choice for a WebSocket server, but it's built on
  Boost.Asio — a different library from standalone Asio, even though the two
  share an API shape. Sharing one `io_context`/executor type between them is
  not possible without picking one Asio flavor for the whole process.
- **Decision:** Run two fully independent `io_context`s, each with its own
  thread pool: `ExchangeServer`'s (standalone Asio, order entry) and
  `MarketDataServer`'s (Boost.Asio, via Beast). They share no executor or
  socket type — only the `OrderRouter` and `MarketDataPublisher` instances,
  which are Asio-agnostic. `ExchangeServer` owns a `MarketDataServer` and
  runs it on its own dedicated thread.
- **Alternatives considered:** Migrate order entry onto Boost.Asio so
  everything shares one `io_context` — rejected: unnecessary churn to
  already-working, tested Phase 2 code for a benefit (one thread pool instead
  of two) that doesn't matter at this scale.
- **Implementation:** `include/exchange/server/exchange_server.hpp`/`.cpp`
  (owns both stacks); `include/exchange/server/marketdata/market_data_server.hpp`/`.cpp`.
- **Consequences:** Two thread pools, two shutdown sequences to coordinate
  (see `D33`) — `ExchangeServer::stop()` tears down market data before
  draining order-entry actors, so nothing can publish into a half-shut-down
  system.
- **Metrics / result:** `tests/server/marketdata/test_integration_marketdata.cpp`
  runs both stacks together in-process, `tsan`-clean.
- **Deviates from plan:** This was an open architectural question the build
  plan flagged rather than resolved; "coexist" was chosen explicitly over
  unifying onto one Asio flavor.

## D28 — `MarketDataPublisher` copies its subscriber list under lock, then delivers outside the lock

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** `publish()` iterates a symbol's subscriber list and
  calls each one's delivery callback. A subscriber may legitimately
  unsubscribe *from within* its own delivery callback (e.g. on an overflow
  triggering `shutdown`, `D30`) — if that callback re-enters
  `MarketDataPublisher::unsubscribe()` while `publish()` still holds the same
  lock the iteration is using, that's a self-deadlock.
- **Decision:** `publish()` takes the subscriber-map lock only long enough to
  copy the current symbol's deliverer list, releases it, then calls every
  deliverer outside the lock. A concurrent `unsubscribe()` during that
  delivery pass simply means this one pass may still deliver to a session
  that unsubscribed moments ago — acceptable (the session's own connection
  discards or ignores it) versus a deadlock, which is not.
- **Alternatives considered:** A recursive mutex — rejected: papers over the
  reentrancy rather than making the ordering explicit, and still serializes
  delivery across all subscribers of a symbol for no benefit.
- **Implementation:** `include/exchange/server/marketdata/market_data_publisher.hpp`.
- **Consequences:** Any future change to `publish()` must preserve
  "copy-under-lock, deliver-outside-lock" — reintroducing a lock held across
  a delivery callback reintroduces the deadlock.
- **Metrics / result:** `tests/server/marketdata/test_market_data_publisher.cpp`
  covers unsubscribe-from-within-delivery directly; full suite `tsan`-clean.
- **Deviates from plan:** No — the plan's pub/sub sketch didn't specify lock
  discipline; this was decided during implementation.

## D29 — Subscribe/unsubscribe route through the same per-symbol actor queue as submit/cancel

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** "Read a snapshot, then join the live feed" must be
  atomic relative to concurrent order activity on that symbol, or a
  subscriber can miss (or double-see) an event that lands between the
  snapshot read and the subscription taking effect. A first implementation
  routed `subscribe` through the actor's queue but applied `unsubscribe`
  directly to the publisher — a subscribe immediately followed by an
  unsubscribe for the same session could have the unsubscribe "lose" to a
  not-yet-processed subscribe, confirmed by a failing test.
- **Decision:** Both `subscribe` and `unsubscribe` are messages on
  `SymbolEngineActor`'s own queue (`SubscribeMsg`/`UnsubscribeMsg`), giving
  them strict FIFO ordering against each other and against submit/cancel for
  the same symbol — the same discipline `D21` already established for
  orders.
- **Alternatives considered:** A separate lock around subscribe/unsubscribe
  only — rejected: still racy against the actor's own submit/cancel
  processing, which is what actually determines snapshot content.
- **Implementation:** `include/exchange/server/symbol_engine_actor.hpp`/`.cpp`
  (`handle_subscribe`/`handle_unsubscribe`); `include/exchange/server/order_router.hpp`/`.cpp`
  (`route_subscribe`/`route_unsubscribe`).
- **Consequences:** Any future per-symbol operation that must be ordered
  relative to orders (not just subscriptions) belongs on this same queue.
- **Metrics / result:** `tests/server/marketdata/test_market_data_connection.cpp`
  "05 unsubscribe stops further delivery" exercises the race directly.
- **Deviates from plan:** The plan called for subscribe atomicity but didn't
  anticipate the unsubscribe race; found and fixed during implementation.

## D30 — Bounded per-subscriber outbound queue; overflow disconnects rather than blocking or growing unbounded

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** A delivery callback fires from a `SymbolEngineActor`
  worker thread whenever a subscribed symbol publishes. It must never block
  that thread (it would stall matching for everyone on that symbol), and an
  unbounded queue for a slow subscriber grows memory without limit.
- **Decision:** Each `MarketDataConnection` owns a bounded
  `ThreadSafeQueue<MarketDataEvent>` (`try_push`, never blocking `push`). A
  failed `try_push` disconnects that session (`shutdown(nullptr)`, itself a
  non-blocking `post`) rather than blocking the actor or dropping the event
  silently — a silent drop would defeat gap detection (`D32`), a disconnect
  is an honest, detectable signal.
- **Alternatives considered:** Drop the oldest/newest event silently on
  overflow — rejected: a subscriber that thinks it has a gap-free feed but
  silently missed an update is worse than one that's cleanly disconnected
  and can reconnect/resnapshot.
- **Implementation:** `include/exchange/server/thread_safe_queue.hpp`
  (bounded mode, `try_push`/`try_pop`); `include/exchange/server/marketdata/market_data_connection.hpp`/`.cpp`
  (`deliver_fn`).
- **Consequences:** `MarketDataServerConfig::outbound_queue_capacity` is the
  one knob operators have for the throughput-vs-memory tradeoff per
  subscriber.
- **Metrics / result:** `tests/server/marketdata/test_integration_marketdata.cpp`
  "04 a subscriber whose queue overflows..." proves overflow triggers a
  clean disconnect and the server stays healthy for a subscriber connecting
  afterward.
- **Deviates from plan:** No — matches the plan's "slow/stalled subscriber"
  scenario, though proving it needed real iteration (see that test's own
  comments on why a flood of separate orders doesn't reliably trigger it).

## D31 — Market-data Beast/Asio executors are concrete (`io_context::executor_type`), never `any_io_executor`

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** `boost::asio::strand<boost::asio::any_io_executor>`
  combined with `bind_executor` on a composed Beast operation (accept, read,
  write) fails to compile in this Boost/Beast version — `any_io_executor`'s
  public interface doesn't provide the legacy `on_work_started`/
  `on_work_finished` members Beast's internal saved-handler machinery still
  relies on. Confirmed as a known, unresolved upstream issue
  (boostorg/beast#2775), not a mistake in this codebase.
- **Decision:** Every market-data WebSocket/TCP type
  (`WsExecutor = io_context::executor_type`, `WsTcpStream`, `WsTcpSocket`,
  `WsAcceptor`) uses this concrete executor throughout, never the type-erased
  `any_io_executor`.
- **Alternatives considered:** Downgrading or pinning a different
  Boost/Beast version — rejected without evidence it's actually fixed
  upstream; the concrete-executor workaround is simple and has no
  discovered downside for a single-process server.
- **Implementation:** `include/exchange/server/marketdata/market_data_connection.hpp`
  (the `WsExecutor`/`WsTcpStream`/`WsTcpSocket`/`WsAcceptor` aliases, used
  throughout `market_data_connection.*` and `market_data_server.*`).
- **Consequences:** Any new Beast-based type in this codebase must reuse
  these aliases rather than reaching for `any_io_executor`.
- **Metrics / result:** Compiles clean under `-Werror`; full market-data
  suite green under `debug`/`asan`/`tsan`.
- **Deviates from plan:** Not anticipated by the plan; discovered as a build
  error during implementation and root-caused via the upstream issue rather
  than worked around blindly.

## D32 — Per-symbol monotonic market-data sequence number, independent of the `OrderId` sequence

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** A subscriber needs to detect gaps in its feed. The
  existing router-owned `OrderId` sequence (`D21`) is global across symbols
  and only advances on orders, not on every book/trade event, so it can't
  serve as a per-symbol event sequence.
- **Decision:** Each `SymbolEngineActor` owns its own `market_sequence_`
  counter, incremented once per published event (trade or book_update) and
  included in every `SnapshotEvent`/`TradeEvent`/`BookUpdateEvent`. A
  snapshot carries the sequence of the most recently published event, so the
  first live event after subscribing is always exactly `sequence + 1` — no
  gap, no overlap, by construction rather than by reconciliation.
- **Alternatives considered:** Reuse the global `OrderId` sequence directly —
  rejected: it doesn't advance on every market-data-relevant event (e.g. a
  cancel that removes a level) and is shared across symbols, which would
  make per-symbol gap detection meaningless.
- **Implementation:** `include/exchange/server/symbol_engine_actor.hpp`/`.cpp`
  (`market_sequence_`, `next_market_sequence()`, `handle_subscribe`).
- **Consequences:** Sequence numbers are only comparable within one symbol,
  never across symbols — this is by design, not a limitation to fix later.
- **Metrics / result:** `tests/server/marketdata/test_integration_marketdata.cpp`
  "02 a late subscriber gets an accurate snapshot and a gap-free incremental
  stream" asserts the exact sequence continuity.
- **Deviates from plan:** No — matches the plan's gap-free-feed requirement;
  the exact mechanism (shared counter, pre-increment snapshot value) was
  decided during implementation.

## D33 — An acceptor's `close()` must run on the same strand as its own accept-loop re-arm

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** `stop()` closes the listening acceptor from
  whatever thread calls it (the caller/test thread), while `do_accept()`'s
  completion handler re-arms the next `async_accept()` from whatever io
  thread just finished the previous one. With more than one io thread,
  ThreadSanitizer confirmed a **real** data race between these two — not a
  theoretical one — on `MarketDataServer`'s acceptor (and, by the same code
  shape, `ExchangeServer`'s).
- **Decision:** Both `ExchangeServer` and `MarketDataServer` gain a
  dedicated `accept_strand_`. `do_accept()`'s `async_accept()` call is bound
  to it; `stop()` posts the `close()` onto the same strand and waits (via a
  `promise`/`future`) for it to actually run before proceeding. A bare
  `post()` onto the raw `io_context` (tried first) is **not** sufficient —
  it doesn't prevent the posted close from running concurrently with a
  re-arm executing on a different io thread; only a strand serializes the
  two against each other.
- **Alternatives considered:** A bare `boost::asio::post()` without a strand
  — tried first, rejected: TSan still reported the race, since post() alone
  doesn't serialize against operations initiated from a completion handler
  on a different thread.
- **Implementation:** `include/exchange/server/exchange_server.hpp`/`.cpp`,
  `include/exchange/server/marketdata/market_data_server.hpp`/`.cpp`
  (`accept_strand_`, `do_accept()`, `stop()`).
- **Consequences:** Any future acceptor (a third transport, say) must follow
  this same strand-close pattern, not just "close from another thread."
- **Metrics / result:** Full suite (138 cases) `tsan`-clean across multiple
  repeated runs, including the specific test that originally surfaced the
  race.
- **Deviates from plan:** Not anticipated; found via `tsan` after the
  market-data capstone tests were otherwise passing, fixed via the same
  "root-cause, don't work around" discipline as `D25`.

## D34 — Suppress one confirmed-benign ThreadSanitizer false positive in Asio's `conditionally_enabled_mutex`

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Running `io_context::run()` from more than one
  thread (this build's io-thread-pool pattern, both stacks) makes TSan flag
  a race in `asio::detail::conditionally_enabled_mutex::scoped_lock`'s
  constructor. Confirmed upstream (chriskohlhoff/asio#983,
  boostorg/beast#1142) as a false positive: the mutex's `enabled_` flag is
  set once at construction and never mutated again, so reading it unlocked
  from another thread is safe — TSan just can't prove that statically.
- **Decision:** Ship a small `tsan_suppressions.cpp` defining
  `__tsan_default_suppressions()`, scoped to exactly
  `race:asio::detail::conditionally_enabled_mutex` — narrow enough that it
  cannot mask a future race in this codebase's own types, only this one
  confirmed-benign upstream pattern.
- **Alternatives considered:** Forcing every `io_context` to a single
  thread to avoid the pattern entirely — rejected: defeats the point of a
  thread pool and doesn't fix anything, since the underlying claim (this
  specific race is benign) is already independently confirmed upstream.
- **Implementation:** `src/server/tsan_suppressions.cpp`, linked as an
  `OBJECT` library directly into `exchange_server_main` and `server_tests`
  (only under `EXCHANGE_TSAN`) — a static-archive `.o` that resolves no
  external symbol is dropped by the linker, so it can't be buried inside
  `server_net`.
- **Consequences:** If a genuinely new TSan finding involving this exact
  Asio internal ever appears, it will also be suppressed — acceptable, since
  the suppression is scoped to a single well-understood, upstream-confirmed
  pattern, not a blanket ignore.
- **Metrics / result:** Full suite (138 cases) `tsan`-clean; before this
  suppression the same warning appeared intermittently across unrelated
  tests that happened to run multiple io threads.
- **Deviates from plan:** Not anticipated; discovered while verifying `D33`'s
  fix and confirmed as a distinct, pre-existing issue rather than a
  consequence of that fix.

## D35 — Order entry gets a new WebSocket gateway calling `OrderRouter` in-process; market data reuses Phase 3 unchanged

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Phase 4 is a browser UI, and a browser cannot open a
  raw TCP socket — only HTTP/WebSocket. Phase 2's order-entry protocol is
  plain TCP, so a browser cannot submit orders to it. Market data has no such
  problem (Phase 3 already chose WebSocket). Order entry therefore needs a
  browser-reachable entry point; market data needs no new server work.
- **Decision:** Add a **new WebSocket listener** (`OrderEntryWsServer`, Boost.
  Beast) to the same process, whose per-connection `OrderEntryWsConnection`
  accepts `new_order`/`cancel` in the same JSON shapes as Phase 2's TCP
  protocol and calls `OrderRouter::route_new_order`/`route_cancel`
  **directly, in-process** — not by proxying over a loopback TCP socket to
  the existing listener. Phase 2's TCP listener stays (scripts/bots still want
  it). This is a **third** deliberately-separate `io_context`/thread-pool
  stack (`D27` extended): it shares only the `OrderRouter` and `OutboundSink`
  instances with the TCP path, never an executor or socket type.
- **Alternatives considered:** (a) Proxy browser orders to the TCP listener
  over loopback — rejected: pointless indirection, and it would hide the fact
  that `OrderRouter` is already transport-agnostic. (b) Replace TCP entirely
  with WebSocket — rejected: bots/scripts/tests legitimately want plain TCP.
  (c) Multiplex order entry and market data on one WebSocket with a `channel`
  field — rejected (`D27`/plan §3.2): the two streams have different traffic
  and failure-handling needs; keep them separate.
- **Implementation:** `server_orderentry` target (Beast); `OrderEntryWsServer`
  (accept loop + strand-serialized `close()`, `D33`), `OrderEntryWsConnection`
  (registers its session on the shared `OutboundSink`, routes through
  `OrderRouter`). Wired into `ExchangeServer` as a third stack on its own
  thread, sharing `next_session_id_` with the TCP acceptor so gateway and TCP
  sessions never collide on the one `OutboundSink`. Default port 9002.
- **Consequences:** Confirms `OrderRouter` is genuinely transport-agnostic —
  any future entry point can call the same routing layer. Any new acceptor
  must follow the shared-session-id and strand-close (`D33`) patterns.
- **Metrics / result:** `tests/server/orderentry/test_integration_gateway.cpp`
  proves a WS-submitted order matches against a TCP-rested order (same book)
  and is visible on the market-data feed; full suite 160/160 green under
  `debug`, `asan`, `tsan`.
- **Deviates from plan:** No — this is plan §3.1 realized.

## D36 — Extract `server_protocol` as the one order-entry codec both transports share; keep `client_tag` confined to the gateway

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** The WS gateway needs the exact order-validation and
  ack/fill/reject serialization the TCP `ConnectionHandler` already has, but
  that codec lived inside `server_net`, which must stay Boost-free (`D20`/
  `D27`). Duplicating order validation into the Beast target would be the
  "two parallel implementations" the plan (§2.3) warns against. Separately,
  the UI wants an opaque `client_tag` echoed on responses so a browser can tie
  a submission to its own acks/fills — a field the TCP protocol doesn't carry.
- **Decision:** Lift `protocol_codec` (+ `wire_types`) into a new **Boost-free,
  Asio-free `server_protocol`** library that both `server_net` (TCP) and
  `server_orderentry` (WS) link — one validation authority, no duplication.
  The `client_tag` is handled **entirely in the gateway**: its codec reuses
  `protocol::parse_client_message` for validation and only additionally lifts
  out the tag; the connection remembers `order_id → tag` (strand-local) and
  splices the tag back onto that order's ack/fill. Nothing about `client_tag`
  is threaded into `OrderRouter`/`OutboundSink`/`SymbolEngineActor` — no Phase
  2 core type changes for a UI convenience.
- **Alternatives considered:** (a) Add Beast to `server_net` — rejected: breaks
  the standalone-Asio/Boost isolation (`D27`). (b) Add a `client_tag` field to
  the internal `OutboundEvent`/`OrderRequest` chain — rejected: churns Phase 2
  core and its tests for a browser nicety. (c) Reimplement parsing in the
  gateway — rejected: duplicates validation, the exact §2.3 anti-pattern.
- **Implementation:** `src/server/CMakeLists.txt` (`server_protocol` target);
  `orderentry/gateway_codec.{hpp,cpp}` (`parse_gateway_request`,
  `serialize_gateway_message`); `OrderEntryWsConnection::tag_by_order_id_`.
- **Consequences:** One place to change order validation forever. Engine-level
  rejects (bad qty/price) carry no order id back to the gateway, so they reach
  the browser untagged — accepted and documented; the common client mistakes
  (parse error, unknown symbol) are handled synchronously *with* the tag.
- **Metrics / result:** `test_gateway_codec.cpp` (10 cases) pins the tag +
  reuse contract; full suite green under all three presets.
- **Deviates from plan:** No — realizes §2.3's "extract shared logic both
  transports call" and §2.4's `client_tag`.

## D37 — Own-order identity comes from the private order-entry connection, not from tagging the shared market-data feed

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** The UI should distinguish "my activity" from everyone
  else's (plan §2.4). But the market-data book is **aggregated per level**
  (`D10`): it exposes no per-order identity, and `D10`/plan §4.1 forbid the UI
  inferring its share of a level. So "highlight my order in the ladder" cannot
  mean "show how much of this level is mine" without violating an invariant.
- **Decision:** Own-activity is identified via the **browser's own private
  order-entry connection**: every `ack`/`fill`/`reject` on it is definitionally
  this tab's, so the "My activity" panel needs no server-echoed identity to be
  correct. The `client_tag` (`D36`) only correlates a *specific submission* to
  its responses. In the ladder, a price level where this tab holds a resting
  order is marked (a dot) — asserting *that a level is mine*, never *how much*.
  Nothing tags the shared market-data stream with an owner.
- **Alternatives considered:** (a) Add an `owner` field to market-data events
  so the shared feed identifies each trade's participants — rejected: scope
  creep, and it would push per-order identity into the aggregated feed against
  `D10`. (b) Client-side inference (guess my share by matching my fills to tape
  trades) — rejected: plan §4.1 ("if the UI ever needs to guess at state,
  that's a missing server message, not a reason to add inference").
- **Implementation:** `web/app.js` — `myOrders`/`myOrderByServerId` keyed by
  `client_tag`; `myRestingLevels` (a `side@price` set) drives the ladder dot.
- **Consequences:** Correct and invariant-preserving with zero server change;
  the ladder cannot show partial-level ownership (an honest limitation of an
  aggregated book, not a bug).
- **Metrics / result:** Verified live in-browser — own resting order shows the
  dot on its level; fills update "My activity" to partial/filled.
- **Deviates from plan:** Interprets §2.4 within `D10`/§4.1 — the plan's
  "distinguish my order" is honored via the private connection rather than a
  feed-level tag.

## D38 — Frontend is plain HTML/CSS/JS with no build step; two separate WebSocket connections

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** The UI's job is to make the backend *visible*, not to
  be a second major learning project in frontend tooling (plan §3.3). A depth
  ladder + trade tape + form is simple list-rendering at personal-project data
  rates.
- **Decision:** A single static `web/` bundle (`index.html` + `app.js` +
  `styles.css`), opened directly or served by any static server
  (`python3 -m http.server`). No framework, no bundler, no `npm`. Two separate
  `WebSocket`s (market data, order entry), each wrapped in a small
  reconnect-with-backoff helper that re-subscribes from scratch on reconnect
  (plan §2.2) rather than resuming a pre-disconnect sequence. Gap detection on
  the per-symbol sequence triggers a resubscribe.
- **Alternatives considered:** React/Vite — rejected for v1: its diffing wins
  don't earn the setup cost for this UI (plan §3.3); revisit only if practicing
  React is itself the goal. One multiplexed connection — rejected (`D35`/§3.2).
- **Implementation:** `web/index.html`, `web/app.js` (`ReconnectingSocket`,
  snapshot/incremental `book` state, ladder/tape render, order form), `web/
  styles.css`, `web/README.md`. `SYMBOLS` mirrors `config/symbols.json`.
- **Consequences:** Zero frontend toolchain to maintain; the two-connection +
  transport-agnostic-router shape already supports future extra clients (plan
  §4.3) with no redesign. Symbol list is static config duplicated in the
  client (there is deliberately no "list symbols" wire message).
- **Metrics / result:** Verified live against a running `exchange_server_main`:
  live ladder/tape, form submit → ack/fill, and a kill-and-restart of the
  server driving both pills to "down"/"Reconnecting…" then recovering to a
  correct fresh snapshot without a page reload.
- **Deviates from plan:** No — realizes §3.3/§3.4/§5.1 (price chart left out of
  v1 per §3.4).

## D39 — Benchmark harness (Google Benchmark microbench + real-TCP load client), replaying one recorded session

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Performance work needs reproducible numbers, not
  guesses. Two different questions — "how fast is the algorithm in isolation"
  vs. "what does the whole networked system deliver" — need two different
  measurements, and before/after comparisons must use identical input or the
  variance drowns the signal.
- **Decision:** Add a `benchmarks/` tree, built only under a dedicated `bench`
  preset (Release, optimization on; never the Debug/sanitizer builds).
  `microbench` (Google Benchmark, fetched) exercises `MatchingEngine` directly;
  `load_client` fires the same flow at a running server over real TCP and
  reports round-trip latency percentiles + throughput. Both replay one
  **deterministic recorded session** (`record_session` writes it; fixed seed, so
  it regenerates identically) so every comparison is apples-to-apples. The
  recorded-session file is git-ignored (2.7 MB, regenerable) and the tools fall
  back to generating the identical sequence in-process.
- **Alternatives considered:** Fresh random synthetic orders per run — rejected:
  makes before/after noisy and untrustworthy. A single combined benchmark —
  rejected: the algorithm ceiling and the delivered end-to-end number are
  different questions, and their gap is itself the interesting measurement
  (networking/concurrency overhead).
- **Implementation:** `benchmarks/{session.hpp,replay.hpp,microbench.cpp,
  record_session.cpp,replay_driver.cpp,load_client.cpp,CMakeLists.txt}`;
  `EXCHANGE_BUILD_BENCHMARKS` option + `bench` preset.
- **Consequences:** A permanent, reproducible way to re-check performance after
  any future change; `replay_driver` is a clean target for a sampling profiler.
- **Metrics / result:** Engine ~77 ns/order (12.9 M orders/s single-threaded);
  end-to-end ~85 µs p50 / ~272 µs p99 over TCP. See `docs/PERF.md`.
- **Deviates from plan:** No — realizes the two-benchmark design and
  recorded-replay-as-source-of-truth.

## D40 — Per-order lifecycle logging is opt-in (`EXCHANGE_LOG`), off by default

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** `log_event` took a global mutex and wrote to `std::cerr`
  synchronously on every received/acked event and *every fill*. A sampling
  profiler of the server under load showed those `write` syscalls dominating the
  server's active CPU (`log_event` 161 samples, the `write` syscall 149, vs.
  `submit_order` 9) — the matching itself was a rounding error. The bottleneck
  was a logging call, found by measurement, not intuition.
- **Decision:** `log_event` returns immediately unless the environment variable
  `EXCHANGE_LOG` is set (read once at first use). The default hot path is now a
  single predicted branch — no lock, no formatting, no syscall. The log is
  observational only (nothing reads it back), so this is a verbosity default,
  not a behavior change; set `EXCHANGE_LOG=1` for manual protocol verification.
- **Alternatives considered:** Asynchronous logging on a background thread —
  rejected as disproportionate (more threads, more TSan surface) for an
  observational log. Removing the log entirely — rejected: it's genuinely useful
  for manual `run-server` verification; opt-in keeps both.
- **Implementation:** `include/exchange/server/log.hpp` (`logging_enabled()` gate).
- **Consequences:** Zero hot-path logging cost by default; manual debugging is
  one env var away. Any future hot-path diagnostics must follow the same
  opt-in-and-cheap-when-off shape.
- **Metrics / result:** Controlled A/B (fresh book): throughput +20 %
  (9.4 k → 11.2–11.5 k orders/s), p99 −11 % (304 → 272 µs), max tail −48 %
  (3.9 → 2.0 ms), repeatable across three runs. Full suite **160/160 green under
  `debug`, `asan`, `tsan`** after the change. Re-profiling shows logging gone
  (0 samples). See `docs/PERF.md`.
- **Deviates from plan:** No — this is the measured, targeted optimization the
  phase calls for; correctness re-verified under sanitizers as required.

---

## D41 — The Phase 6 application layer lives in a dependency-light `custody` lib; the engine/sink/actor stay account-free

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Phase 6 (brokerage/custody/dividends) is a *client* of
  the exchange, not a change to it. It needs account/money types the engine must
  never learn about.
- **Decision:** All account-aware code lives in a new `custody` static library
  (accounts, ledger, dividends, listing, persistence) plus a `server_app`
  composition layer; `matching_engine`/`server_core`/`server_protocol` gain no
  account concept. `custody` depends only on `matching_engine` types +
  `nlohmann_json` + `SQLite3` + threads — no Asio/Boost — so its unit tests join
  the fast `unit_tests` executable.
- **Alternatives considered:** Threading accounts into the sink/actor — rejected:
  it would couple the transport-neutral fan-out to the product and violate golden
  rule 3.
- **Implementation:** `include/exchange/custody/*`, `src/custody/*`,
  `include/exchange/app/*`, `src/app/*`.
- **Consequences:** Phases 1–5 are untouched; the account layer sits beside the
  sink and above the gateway.
- **Deviates from plan:** No.

---

## D42 — `OutboundFill`/`OutboundReject` gain account-neutral fields; the only edits to core server types

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Attribution needs a globally-unique per-fill identity and
  the ability to release reserved shares on an engine reject, but both must be
  derivable without the sink/actor knowing accounts.
- **Decision:** `OutboundFill` carries `fill_seq` (== engine `Fill.sequence`,
  already public on `TradeEvent`); `OutboundReject` carries the rejected
  `order_id` (the sink already routes it by that id). Both are public trade
  properties, not account data.
- **Alternatives considered:** Deriving idempotency from `order_id` — rejected: an
  order has many partial fills. Leaving rejects untagged — rejected: reservations
  would leak on a bad-price sell and the client_tag couldn't be echoed.
- **Implementation:** `include/exchange/server/outbound_sink.hpp`,
  `src/server/symbol_engine_actor.cpp`.
- **Consequences:** Also fixes the pre-existing "engine reject reaches the browser
  untagged" limitation.
- **Deviates from plan:** Extends it — the plan named only `fill_seq`; the
  `OutboundReject.order_id` addition fell out of correct reservation release.

---

## D43 — Fill attribution happens at each session→account delivery point via a shared helper, never in the sink

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Both sides of every trade must reach the ledger for the
  integrity invariant (D45) to be exhaustive, but the sink is keyed by order id
  and must stay account-free.
- **Decision:** A stateless `attribute_fill` helper turns an `OutboundFill` +
  `{account, symbol, side}` into an `AccountFill` and applies it. It is called at
  each place that already knows its account: the browser gateway connection and
  the in-process house client. TCP stays anonymous (D49).
- **Implementation:** `include/exchange/server/orderentry/account_attribution.hpp`,
  used by `order_entry_connection.cpp` and `app/house_client.cpp`.
- **Consequences:** Broker↔broker and broker↔house trades both fully attribute;
  each connection keeps a strand-local `order_id → {symbol, side}` map.
- **Deviates from plan:** No.

---

## D44 — Idempotency key is `(symbol, fill_seq, side)`, not `(fill_seq, side)`

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** `fill_seq` is only unique WITHIN a symbol's engine — each
  `MatchingEngine` has its own sequence, so two symbols' first trades both have
  `fill_seq == 1`. A `(fill_seq, side)` key deduped the second symbol's first fill
  as a false replay (caught by the capstone integration test, not the unit tests).
- **Decision:** The dedupe key includes the symbol. The ledger keeps a
  `unordered_set<string>` of `symbol|seq|side`; the store's `processed_fills`
  table keys on `(symbol, fill_seq, side)`.
- **Implementation:** `custody_ledger.{hpp,cpp}`, `sqlite_store.cpp`,
  `persistent_store.hpp` (`ProcessedFill`).
- **Consequences:** Replay-safe across restart and multi-symbol.
- **Deviates from plan:** Corrects it — the plan asserted `(fill_seq, side)` was
  globally unique; it is not.

---

## D45 — Custody as double-entry with a standing integrity invariant; the house is a real account issued its inventory

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** A corrupted ledger must be caught the moment it happens.
- **Decision:** Every trade is two opposite `AccountFill`s (buyer/seller). The
  house's IPO inventory is an explicit `issue_shares` genesis, and its sell side is
  attributed like any broker's — so `issued(symbol) == house_remaining + Σ broker
  holdings` is an independently-maintained cross-check, exposed on demand
  (`integrity_check`), never a tautology (`house_remaining := issued − Σ` was
  rejected).
- **Implementation:** `custody_ledger.cpp` (`integrity_check*`), `house_client.cpp`.
- **Deviates from plan:** No.

---

## D46 — `CustodyLedger` is mutex-guarded, not an actor

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** The short-sell precheck, net worth, leaderboard, and
  dividend snapshot are synchronous reads on the order/query path; fills arrive
  from many delivery threads.
- **Decision:** One `std::mutex` over the ledger maps (same pattern as
  `RecordingOutboundSink`/`MarketDataPublisher`). At this scale contention is
  negligible and every read is consistent. An actor would force reads through a
  request/response round-trip.
- **Implementation:** `custody_ledger.{hpp,cpp}`. `tsan` gate applies.
- **Deviates from plan:** No.

---

## D47 — No short selling: gateway precheck + share reservation closes the check-then-fill race

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** Two concurrent sells of one account across two
  connections could both pass a naive "qty ≤ held" check then both fill, driving
  the position negative and breaking share conservation.
- **Decision:** The gateway atomically checks-and-reserves shares before routing a
  sell (`try_reserve_shares`), rejecting `insufficient_shares` otherwise; the
  reservation is released across the order's lifecycle (per fill, on cancel, on
  reject). Shares only — cash is not reserved on buys (negative cash in play money
  is visible/tolerable; a documented deferral).
- **Implementation:** `custody_ledger.cpp` (reserve/release),
  `order_entry_connection.cpp`.
- **Deviates from plan:** No.

---

## D48 — Season data comes from a committed static-JSON provider behind a mockable interface; live HTTP deferred

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** Fixtures + results are served by `StaticSeasonProvider` (loaded
  from `config/season_*.json`) behind a `SeasonProvider` interface, so tests are
  hermetic and there is no live-API/licensing dependency. A Boost.Beast HTTP
  provider is a later drop-in behind the same interface, not built now.
- **Implementation:** `custody/season_provider.hpp`, `custody/config_loader.cpp`.
- **Deviates from plan:** No.

---

## D49 — Accounts are gateway-only (signup/authenticate + token); TCP stays anonymous; the browser is a pure consumer

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** Broker identity exists only on the WebSocket gateway: a `signup`
  mints an account + one-time token; `authenticate{account_id, token}` rebinds a
  reconnecting session (token hashed with FNV-1a for stable persistence). Orders
  are refused `not_authenticated` until bound. TCP order entry stays the anonymous
  script/bot path. The UI renders server pushes (welcome/portfolio/leaderboard)
  and computes no money.
- **Implementation:** `account_registry.cpp`, gateway codec/connection, `web/`.
- **Deviates from plan:** No (real passwords/OAuth remain a noted forward-compat).

---

## D50 — `LastTradeCache` is an in-process subscriber to the public feed, seeded with opening prices

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** Net worth values holdings at the latest traded price, sourced from
  a `PriceOracle` the ledger depends on. `LastTradeCache` implements it by
  subscribing to the public `MarketDataPublisher` (a reserved SessionId) and is
  seeded with each club's opening price at listing so net worth is defined before
  the first trade — a legitimate use of the public feed (price discovery is
  public; only counterparty identity is private).
- **Implementation:** `custody/price_oracle.hpp`, `app/last_trade_cache.hpp`.
- **Deviates from plan:** No.

---

## D51 — Season end = gateway freeze flag + ledger cash-out + config-driven restart; no engine change

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** `SeasonController` owns an `atomic<bool>` freeze flag the gateway
  checks (rejecting `market_frozen`); the leaderboard is the final net-worth
  ranking; relegated-club holders are cashed out at the final traded price via
  ledger operations. The season boundary is a config-driven restart (relegation/
  promotion changes next season's `clubs.json`), consistent with symbols being
  startup-only — no dynamic engine delisting. The gateway sees the freeze as a
  bare `atomic<bool>*` so `server_orderentry` needs no dependency on `server_app`.
- **Implementation:** `app/season_controller.{hpp,cpp}`, `brokerage_context.hpp`.
- **Deviates from plan:** No.

---

## D52 — SQLite-backed persistence: load-on-startup + write-through under the ledger mutex

- **Status:** Decided · **Date:** 2026-07-01
- **Context / problem:** The goal is to host live for real users, so accounts,
  cash, positions, and dividends must survive a restart.
- **Decision:** A `PersistentStore` interface (SQLite impl + `NullStore` for
  tests) backs the in-memory ledger/registry/dividend engine: current-state
  upsert tables, reloaded on construction, written through on every mutation.
  Listing is idempotent (re-issue skipped when a symbol is already issued; the
  house re-rests only its remaining inventory) so reconstructing with the same DB
  restores state exactly. SQLite is accessed only under the ledger/registry
  mutexes (one connection, guarded), so it stays `tsan`-clean.
- **Implementation:** `custody/sqlite_store.{hpp,cpp}`, `app/application.cpp`.
- **Deviates from plan:** Extends it — the plan defaulted to in-memory; the user
  chose persistence from the start.

---

## D53 — Dividends are integer cents-per-share, floored at zero, idempotent per gameweek; formula is config

- **Status:** Decided · **Date:** 2026-07-01
- **Decision:** At `T_lock` the engine freezes every broker's holdings into
  immutable `PositionSnapshot` rows (so a broker who sells before payout still
  gets the locked-quantity dividend); at `T_payout` it credits `qty ×
  dividend_per_share`, where the per-share amount is an integer sum of
  win/draw/loss + goal + clean-sheet weights (from `config/dividends.json`),
  floored at zero. Both operations are idempotent (once per gameweek) and
  restart-safe. A lightweight `Scheduler` thread fires them against fixture times
  via an injected clock.
- **Implementation:** `custody/dividend_engine.{hpp,cpp}`, `app/scheduler.{hpp,cpp}`.
- **Deviates from plan:** No.

---

## Results / metrics

Updated as the TDD cycle progresses (see the `run-tests` / `tdd-feature` skills).

- **Test suite:** 39 Catch2 cases (plan's 10 + review's additions, de-duplicated;
  review's dry-run test #40 dropped per `D17`). Written **before** the implementation.
- **RED baseline (2026-07-01):** stub compiled + linked; **3/39 passing, 36 failing**
  (incl. 1 segfault where a test dereferenced the empty fills the stub returned) —
  confirming the interface is coherent and the tests are not vacuous.
- **GREEN (Debug, 2026-07-01):** **39/39 passing**, clean compile under strict
  `-Werror` (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion`). ~0.17 s suite.
- **GREEN (ASan/UBSan, 2026-07-01):** **39/39 passing** with Address + Undefined-
  Behavior sanitizers — the real proof for `D2`/`D3`/`D4`: no iterator/reference
  invalidation, no use-after-free, no leaks, no UB. ~2.06 s suite.
- **Implementation size:** engine ~190 lines (`src/matching_engine.cpp`) + interface
  headers; well within the plan's "a few hundred lines" estimate.
- **Baseline perf:** not measured in Phase 1 (correctness-first; the `std::map`
  baseline is the number to beat when Phase 5 replaces the container — `D2`).

---

## Phase 2 results / metrics

- **Test suite:** 51 new Catch2 cases across 9 files (`ThreadSafeQueue` 7,
  `OrderIdAllocator` 3, `OutboundSink` 5, `SymbolEngineActor` 6,
  `OrderRouter` 5, `protocol_codec` 8, `symbol_registry` 8,
  `ConnectionHandler` 6, `ExchangeServer` 4/`test_integration_multi_client`),
  written before each corresponding implementation (TDD, `tdd-feature`
  discipline generalized by analogy).
- **Full suite:** 90/90 passing (39 Phase 1 + 51 Phase 2), green under
  `debug`, `asan`, and the new `tsan` preset (`D26`) — no data races reported
  anywhere in the Phase 2 surface.
- **A real concurrency bug caught by the test suite itself:** the load-smoke
  integration test hung in teardown due to an `io_context` work-starvation
  race (see `D25`) — found and fixed via the test, not by inspection.
- **Manual end-to-end verification:** `exchange_server_main` run as a
  standalone process, driven from a separate Python client process over raw
  TCP — ack/fill/reject round-trip and clean SIGINT shutdown all confirmed
  (see the `run-server` skill).
- **Definition of Done (build plan, top of document):** satisfied — see
  `tests/server/test_integration_multi_client.cpp` for the automated proof
  (multi-client, multi-symbol, isolated fills, no data races) rather than
  manual poking.

---

## Phase 3 results / metrics

- **Test suite:** 48 new Catch2 cases across 8 files: extensions to
  Phase 2's own suite (`ThreadSafeQueue` bounded mode 7,
  `SymbolEngineActor` publish/subscribe 8, `OrderRouter` subscribe routing
  4) plus five new files (`MarketDataPublisher` 8, `market_data_codec` 9,
  `MarketDataConnection` 5, `MarketDataServer` 3,
  `test_integration_marketdata` capstone 4), written before each
  corresponding implementation.
- **Full suite:** 138/138 passing (39 Phase 1 + 51 Phase 2 + 48 Phase 3),
  green under `debug`, `asan`, and `tsan` — no data races reported anywhere
  in the Phase 3 surface, including two genuine, TSan-confirmed races found
  and fixed during this phase (`D33`) rather than in Phase 2's code.
- **A design that needed real iteration:** proving the bounded-queue
  overflow/disconnect behavior (`D30`) deterministically, independent of
  execution speed, took multiple attempts — OS socket buffers absorb far
  more than expected on this platform, and a flood of *separately*-resting
  orders turns overflow into a rate race between the actor's publish rate
  and the connection's write-completion rate that resolves differently
  under ASan/Debug than under ThreadSanitizer. The test that stuck: one
  order crossing many resting orders in a single match pass, which publishes
  its events in a tight, uninterrupted loop with no possible interleaving —
  deterministic on every configuration.
- **Definition of Done (see "Project" above):** satisfied — see
  `tests/server/marketdata/test_integration_marketdata.cpp` for the
  automated proof (multi-subscriber ordering, gap-free late-subscriber
  stream, per-symbol isolation, overflow-disconnect-then-recovery).

---

## Phase 4 results / metrics

- **Backend test suite:** 22 new Catch2 cases across 4 files
  (`gateway_codec` 10, `OrderEntryWsConnection` 6, `OrderEntryWsServer` 3,
  `test_integration_gateway` capstone 3), written alongside each
  implementation (test-first for the codec; harness-driven for the Beast
  connection/server, matching the Phase 3 discipline).
- **Full suite:** 160/160 passing (39 Phase 1 + 51 Phase 2 + 48 Phase 3 +
  22 Phase 4), green under `debug`, `asan`, and `tsan` — the new third
  transport (`server_orderentry`) is `tsan`-clean, including the shared
  `OutboundSink`/`next_session_id_` and the strand-serialized acceptor close
  (`D33`).
- **One shared-authority refactor, not a duplication:** `protocol_codec` was
  lifted into `server_protocol` so the TCP and WebSocket order-entry paths
  validate through the exact same code (`D36`) — the plan's §2.3 anti-drift
  guidance realized structurally rather than by convention. Existing
  `ExchangeServerConfig` call sites were updated for the new `order_entry_ws_
  port` field; no test was weakened.
- **Frontend (`web/`):** plain HTML/CSS/JS, no build (`D38`). Verified live
  in a browser against a running `exchange_server_main`: depth ladder and
  trade tape update from real server events with no polling; an order
  submitted through the form reaches the engine via the gateway → `Order
  Router` and its fill is visible in the same live view; own resting orders
  are dot-marked on their ladder level and tracked in "My activity"; and a
  deliberate server kill drove both connection pills to "down"/"Reconnecting…"
  then recovered to a correct fresh snapshot on restart, without a page
  reload.
- **Definition of Done (see "Project" / plan §6):** satisfied — a browser
  watches the book update live, submits orders that reach the matching engine
  through the new gateway (proven to hit the same book as the TCP transport by
  `tests/server/orderentry/test_integration_gateway.cpp`), and recovers
  cleanly across a disconnect. The UI holds no matching/pricing/book-
  reconstruction logic beyond replaying the server's own snapshot+increment
  protocol (plan §4.1).

---

## Phase 5 results / metrics

Full log in `docs/PERF.md`. Summary:

- **Harness:** `benchmarks/` — a Google Benchmark microbench of the pure engine
  and a real-TCP `load_client`, both replaying one deterministic recorded
  session (`D39`). Built under the `bench` preset (Release).
- **Baselines (Apple M5, `-O3`):** engine ~77 ns/order = **12.9 M orders/s**
  single-threaded; end-to-end over TCP ~96 µs p50 / ~304 µs p99 (closed loop).
- **Measure-first payoff:** the concrete target (sub-ms p99 matching; ≥ tens of
  thousands orders/sec) was **already met ~400× over by the engine before any
  optimization** — matching is < 0.1 % of end-to-end latency. Profiling
  (macOS `sample`) then pointed at the real bottleneck: synchronous per-order
  stderr logging dominating the server's active CPU.
- **One kept optimization (`D40`):** logging made opt-in → **+20 % throughput,
  −11 % p99, −48 % max tail**, repeatable, with the full suite **160/160 green
  under `debug`/`asan`/`tsan`** afterward (`tsan` mandatory here — a faster
  system with a new race is a regression).
- **Data-backed declines:** the flat array-indexed book (the plan's headline
  candidate), `Order` struct layout, a lock-free queue (no actual contention in
  this workload), and the publish-path `get_book_snapshot` (0 samples at
  realistic book sizes) — each declined with the specific number that showed it
  wasn't the bottleneck.
- **Definition of Done (plan §6):** satisfied — reproducible micro + end-to-end
  numbers from replayed real order flow; every implemented change justified by
  profiling; one measured, repeated improvement; sanitizers green after it; the
  target hit and the stopping point articulated; and a candidate consciously
  declined on the data.

---

## D54 — The plan's `MatchResultProvider` is Phase 6's existing `SeasonProvider`; the synthetic world is just its second implementation

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Phase 7's plan (§2.1/3.1) centers on extracting a
  `MatchResultProvider` interface so the dividend engine is written against an
  abstraction with the synthetic generator and the live source as two
  interchangeable implementations. Phase 6 already made exactly this decision
  (`D48`): `SeasonProvider` (fixtures() + results(gameweek)) with
  `StaticSeasonProvider` behind it, consumed by `Scheduler`/`DividendEngine`.
- **Decision:** No new interface and no rename. `SyntheticWorldSimulator`
  implements `custody::SeasonProvider` as-is; the Scheduler's injected `Clock`
  (also already there, `D53`) is the plan's "clock abstraction". The only edit
  to Phase 6 code in the whole phase is a defaulted `operator==` on
  `Fixture`/`MatchResult` (value-type hygiene every sibling struct already had).
  The simulator pre-generates the full season (the Elo trajectory is
  sequential state) but gates `results(gw)` on the injected clock — rows are
  served only after their fixture's final whistle, so the future is never
  visible to any consumer, scheduler or bot alike.
- **Alternatives considered:** Renaming/reshaping to the plan's literal sketch
  (`fixtures_for_gameweek`/`result_for`) — churns every Phase 6 call site for
  zero behavior; a per-fixture stats payload (possession/cards/MOTM) — the
  shipped dividend formula (`D53`) consumes only goals, so those fields would
  be dead weight generated for no consumer.
- **Implementation:** `sim/synthetic_world.{hpp,cpp}` (Elo generative model:
  points-seeded ratings via the public mapping in `sim/elo.hpp`, home
  advantage, Poisson goals swung by expectation, post-match rating updates;
  circle-method double round-robin with seed-shuffled pairings);
  `custody/season_provider.hpp` (the two `operator==`s).
- **Consequences:** Every simulated season exercises the literal production
  dividend/custody path; a live provider stays a drop-in (`D48` unchanged).
  Pre-generation makes worlds cheap to build and byte-identical per seed.
- **Metrics / result:** Structural tests pin the round-robin (each club once
  per gameweek, every ordered pair exactly once) and the clock gate; a
  20-club world generates 380 fixtures/38 gameweeks.
- **Deviates from plan:** Only in letter (names/shapes) — recorded here; the
  substance (one interface, two implementations, engine never sees which) is
  exactly the plan's 3.1.

---

## D55 — One master seed, a splitmix64 seed tree, and role-fixed streams

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Reproducibility (plan §3.4) requires that no
  component ever seeds from entropy, and that streams don't alias (a bot
  drawing from the world's stream would make "add one bot" change the season).
- **Decision:** `SeedTree(master)` derives sub-seeds via splitmix64: stream 0
  = the world, stream 1+i = bot i — so the same master seed produces the same
  world regardless of bot count. Each bot further derives THREE independent
  streams (parameter draw, belief noise, policy randomness) by xoring fixed
  tags before splitmix64, so drawing archetype parameters never perturbs
  in-season decisions. Engines are `std::mt19937_64` + std distributions
  (plan §5.1); the determinism contract is "same build, same machine" (libc++
  distributions are implementation-defined across stdlibs, deterministic
  within one).
- **Alternatives considered:** hand-rolled distributions for cross-platform
  bit-stability — not required by the plan and more code to trust; per-bot
  `std::random_device` — the exact anti-pattern the plan calls out.
- **Implementation:** `sim/random.hpp` (splitmix64 + SeedTree),
  `sim/simulated_clock.hpp` (the monotonic fast-forward clock every
  time-dependent component reads via the Phase 6 `Clock` seam).
- **Consequences:** "Rerun the same season with a tweaked formula" isolates
  the tweak as the only variable — the tuning workflow the phase exists for.
- **Metrics / result:** Same master seed → identical fleets, worlds, and full
  season reports (test 01); different seed → different season.
- **Deviates from plan:** No.

---

## D56 — Belief isolation is enforced by construction: private world state with no accessor, belief models built from public value types only

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** The one rule that makes the phase meaningful (plan
  §3.3/4.1): a bot's `BeliefModel` must never read the world's true evolving
  Elo state, or the market silently collapses into "everyone agrees, nobody
  trades".
- **Decision:** Enforce with types, not discipline. The true ratings live
  only inside `SyntheticWorldSimulator::generate_results` local state and are
  never stored with an accessor; the class's entire public surface IS
  `SeasonProvider` (fixtures + clock-gated final results). `BeliefModel`
  consumes only `ClubConfig` (public listing points), `Fixture`/`MatchResult`
  (public results), and its own seed — it does not know the simulator type
  exists. Disagreement channels: private seeding noise, private per-update
  misreading noise, per-bot reaction weight K, per-bot valuation
  optimism/anchoring/horizon, and (biased fans) a permanent, evidence-immune
  per-club bias applied on read. The public points→Elo mapping itself
  (`sim/elo.hpp`) is shared world/bots on purpose — it's methodology, not
  state.
- **Alternatives considered:** runtime access-flagging or friend-based
  auditing — weaker than simply having no code path; belief convergence to
  truth via shared update rules is expected and fine (Elo updates from shared
  results are contractive) — the INVARIANT is about reading state, not about
  beliefs being wrong forever.
- **Implementation:** `sim/belief_model.{hpp,cpp}`, `sim/elo.hpp`,
  `sim/synthetic_world.{hpp,cpp}`; regression tests in
  `tests/sim/test_belief_model.cpp` (the file never includes
  synthetic_world.hpp; different seeds → real disagreement on identical public
  data; fan bias survives any amount of contrary evidence).
- **Consequences:** The market has a structural reason to trade all season;
  the "leak" bug class is unrepresentable rather than merely tested-against.
- **Metrics / result:** Belief tests green; the mixed-fleet season keeps
  trading to gw38 (test 02/04) — the observable consequence of preserved
  disagreement.
- **Deviates from plan:** No — this is the plan's own hard rule, realized.

---

## D57 — Bots are lock-step WebSocket gateway clients, and a per-symbol shadow book both predicts and verifies every fill

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Two of the plan's demands pull against each other:
  bots must be ordinary clients of the real, multi-threaded gateway (§3.2 — no
  backdoors), yet a season must be byte-for-byte reproducible from a seed
  (§2.5). Concurrent client submissions have no deterministic arrival order,
  and the wire protocol has no "order complete" marker (an ack is followed by
  0..k fills; cancels get no response at all), so naive clients would need
  timeouts/sleeps — both nondeterministic and slow.
- **Decision:** Three interlocking mechanisms:
  (1) **Lock-step turns** — one action in flight at a time, bots in fixed
  fleet order, so each symbol's actor-queue arrival order is a pure function
  of the seed.
  (2) **A `ShadowBook` per symbol** — a pure mirror of the engine's matching
  semantics (`D2`–`D8`) that the harness runs every order through FIRST:
  `preview()` says exactly which fills the engine will produce, so every
  socket read is an exact blocking read (ack, then per fill: fill+portfolio;
  maker's copies on the maker's socket), no timeouts anywhere. Every actual
  fill is then VALIDATED field-by-field against the prediction, and every
  gameweek's dividend credits against an independently recomputed oracle over
  harness-tracked record-date holdings — a full season is a continuous
  differential test of the whole stack. The house's IPO ask enters the shadow
  book with an unknown wire id, learned from the first fill's counterparty.
  (3) **Ordering guarantees already in the stack** — the actor publishes the
  maker's fill before the taker's (`symbol_engine_actor.cpp`), sink delivery
  posts through each connection's strand (FIFO), and `LastTradeCache`/house
  attribution run synchronously on the actor thread before the taker's fill
  can even be written — so "the taker read its fill" implies every observer's
  state is already settled. Cancels (response-less) are fenced by a
  `get_portfolio` round trip on the cancelling bot's connection: its response
  proves the gateway strand processed the cancel frames, hence the
  route_cancel calls are queued ahead of any later order on those symbols.
  A 120 s `SO_RCVTIMEO` on bot sockets is deadlock insurance only — a read
  that waits is by construction a protocol bug, surfaced as an error.
- **Alternatives considered:** async clients + quiescence polling
  (`wait_until` style) — timing-dependent state reads are exactly how
  run-to-run divergence creeps in; reading maker notifications with small
  timeouts — same flaw; having bots bypass the gateway in-process — violates
  §3.2 AND would skip fill attribution (the ledger would never see them);
  deriving expected fills from the taker's own messages only — impossible,
  the message count is the unknown.
- **Implementation:** `sim/shadow_book.{hpp,cpp}` (+`tests/sim/test_shadow_book.cpp`),
  `sim/gateway_client.{hpp,cpp}`, `sim/season_simulator.{hpp,cpp}`
  (turn protocol, fences, dividend oracle, canonical report);
  `tests/server/sim/test_season_simulator.cpp`.
- **Consequences:** Byte-for-byte seasons on the real server (no engine or
  gateway change); every simulated season doubles as a matching+custody
  differential test; the shell must pre-validate what the gateway would
  reject (cash cover, sell availability, bounds) so any reject is a loud
  failure — which is also what makes bots well-behaved clients.
- **Metrics / result:** Full 38-gameweek, 20-club, 20-bot season: 1.2 s
  wall-clock, ~1,700 trades / ~10,300 shares, rerun diff-identical; ~$51k of
  dividends credited with zero oracle mismatches; ledger integrity holds
  end-of-trading (checked before relegation write-off, which by design
  unbalances relegated symbols, `D51`).
- **Deviates from plan:** Additive — the plan asked for determinism and
  bots-as-clients; the shadow-oracle mechanism is how both hold at once, and
  it grew the plan's `decide()` sketch into cancels+intents (real strategies
  must manage resting quotes).

---

## D58 — Six archetypes scaled by parameter randomization; the sim owns its share economy (IPO overhang finding)

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Plan §2.3/3.5: a small archetype set instantiated
  with randomized parameters, validated by the single-vs-mixed contrast
  (§2.5). First measured runs failed that contrast instructively: closing
  prices sat pinned at the opening all season and the fundamentalists-only
  run OUT-traded the mixed fleet.
- **Decision:** All six archetypes from the plan (fundamentalist, momentum,
  contrarian, noise/liquidity, biased fan, fixture-aware bettor), each a
  short readable rule (§4.2), instantiated by cycling with per-bot randomized
  parameters from the seed tree. Two measured tuning decisions on top:
  (1) **The sim chooses its own listing economy.** The pinned prices were the
  house's giant fixed-price IPO ask acting as a price ceiling: with
  production's `share_divisor=50`, bot wealth can't absorb the inventory, so
  the tape never moves and return-driven archetypes never wake. Sim default
  is `share_divisor=200` (a few hundred shares/club vs 20×$10k of bot cash):
  the primary market clears in the opening gameweeks and secondary price
  discovery carries the season. `--share-divisor` restores production sizing.
  (2) **Fundamentalists lean on the market** (`market_anchor` 0.25–0.50) and
  belief update-noise is small relative to Elo contraction — so a
  fundamentalists-only market genuinely converges and goes quiet (§2.5's
  premise), while diverse fleets keep re-opening gaps.
- **Alternatives considered:** equal-total-volume as the mixed-vs-single
  criterion — misleading, since both runs share the same legitimate
  initial-mispricing sort; the two-regime comparison (back-half volume) is
  the honest signal. Hand-designing 20 bots — the plan's own anti-goal.
- **Implementation:** `sim/strategy_policy.hpp`, `sim/archetypes.{hpp,cpp}`
  (policies + `make_bot_fleet`), `sim/valuation_model.{hpp,cpp}` (public
  points→price mapping + deliberately myopic per-bot dividend horizon — full
  38-gameweek dividend value would exceed prices and make every bot a
  permanent buyer); tests in `tests/sim/test_archetypes.cpp` and capstone 02.
- **Consequences:** Bot count scales freely (20 = `--bots 20`, criterion 6);
  the IPO-overhang finding is a real market-microstructure observation about
  the Phase 6 economy worth knowing before pointing real brokers at it.
- **Metrics / result:** 6-club/8-bot seasons: fundamentalists-only back-half
  volume 12 shares vs mixed 287 (≈24×), total price travel ≈9× higher mixed;
  in the 38-gameweek flagship run the leaderboard orders coherently by
  archetype (value/fan top, contrarian paying for fading real trends, noise
  ≈flat).
- **Deviates from plan:** No — §2.5 explicitly frames these thresholds as the
  tuning loop this phase exists to run.

---

## Phase 7 results / metrics

- **Test suite:** 261 Catch2 cases green under `debug` — the 209 pre-phase
  baseline plus 52 new (foundations, world, beliefs, valuation, archetypes,
  shadow book, and the 4 season-capstone integration cases running 7 full
  seasons). `asan` and `tsan` runs recorded below.
- **Determinism (criterion 2):** the same command run twice produces
  diff-identical output — full canonical report including every closing
  price, dividend cent, and leaderboard row (`test 01` + manual 38-gameweek
  double-run).
- **The flagship single command (criterion 1):** `season_sim --seed 42 --bots 20`
  simulates the full 38-gameweek, 20-club season in **≈1.2 s** (debug build!)
  — ~1,700 trades, ~10,300 shares, ~$51k dividends, integrity ok.
- **Disagreement drives the market (criterion 3):** single-archetype seasons
  go quiet once sorted (back half: 12 shares) vs mixed staying alive (287);
  plan §1.1 observed in vivo.
- **Real-code guarantee (criterion 4):** dividends/custody/leaderboard come
  from the unmodified Phase 6 engine fed via `SeasonProvider` + injected
  clock; every fill and every dividend cent cross-checked continuously
  against independent oracles (`D57`).
- **Belief isolation (criterion 5):** `tests/sim/test_belief_model.cpp` — and
  the one-sentence why: bots trade only because they disagree, so a belief
  model that could read the true ratings would quietly delete the market's
  reason to exist.
- **Archetype scaling (criterion 6):** `make_bot_fleet(count)` cycles 6
  archetypes with per-bot randomized parameters — 4 or 20 bots is a flag, not
  new design work.

## D59 — One season recording, appended at the harness's already-verified observation points

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Phase 8 (plan §2.1/3.2) needs every trade, dividend,
  match result and gameweek transition in ONE ordered, timestamped, sequenced
  log — the source every dashboard panel projects from. The plan sketches
  tapping "AccountFill × 2" and the dividend engine, which reads as
  server-side hooks: callbacks in the gateway strands, the house client and
  the scheduler thread. That shape has three costs: trade events need pairing
  of two attribution callbacks racing on different strands, cross-run
  byte-determinism of the log dies with multi-threaded append order, and
  Phase 6 code gets touched in several places for a phase that promises to
  change nothing about how it works.
- **Decision:** The recording is appended by the Phase 7 harness, on its one
  orchestrator thread, at observation points the lock-step protocol has
  ALREADY verified against the real stack: a Trade event is emitted where the
  taker's fill was read off the real socket and matched to the shadow book
  (both accounts known — maker owner is the shadow book's prediction, itself
  validated); Dividend events are emitted only after the per-gameweek oracle
  check passed, so they mirror cents the engine verifiably credited;
  MatchResult/GameweekBoundary come from the orchestrator's own season loop.
  Initial conditions are events too (`AccountCreated`, `Listing`), because a
  log that starts mid-air cannot answer "whose cash is what" — and season-end
  gets `RelegationSettlement` events, because Phase 6's cash-out moves money
  without a trade and every final-state projection would silently diverge
  without them. Single producer + seeded harness ⇒ the recording (and its
  JSONL file) is byte-for-byte reproducible per seed, same standard as the
  Phase 7 report.
- **Alternatives considered:** Server-side taps (gateway/house/scheduler
  callbacks) — racy append order, (symbol, fill_seq)-keyed pairing buffer for
  trades, edits across Phase 6; rejected as strictly more machinery for a
  worse determinism story. A recording without initial-state/relegation
  events (the plan's literal 4-type enum) — leaderboard/holdings projections
  would need a second out-of-band input (or would just be wrong at season
  end); rejected: event-sourcing applied consistently means initial state and
  settlement are events like everything else.
- **Implementation:** `observer/season_event.{hpp,cpp}` (flat struct + per-kind
  factory helpers), `observer/season_recording.{hpp,cpp}` (mutex-guarded
  append/slice/listeners + JSONL write-through sink),
  `observer/season_event_codec.{hpp,cpp}` (one JSON object per event, same
  shape on the wire and on disk); hooks in `sim/season_simulator.cpp`
  (`record_initial_events`, `record_trade`, `deliver_results`,
  `settle_gameweek_dividends`, boundary + relegation blocks in
  `run`/`finalize`), all gated on `SeasonConfig::recording != nullptr`.
- **Consequences:** Phase 6 is untouched (hard constraint §4.1 holds); the
  recording inherits the harness's differential-test guarantees instead of
  needing its own; a non-simulated (human) season is NOT recorded by this
  path — if that's ever wanted, a server-side recorder can feed the same
  `SeasonRecording` type without changing consumers.
- **Metrics / result:** `test_season_observer.cpp` §02: two seed-11 seasons
  produce identical event vectors and byte-identical JSONL files. A default
  38-gameweek/20-bot season = 5,611 events, ~1 s to simulate and record.
- **Deviates from plan:** Yes — §2.1's tap points moved from the account layer
  into the harness (recorded here), and the event enum gained
  `AccountCreated`/`Listing`/`RelegationSettlement`; §2.1's separate
  trade/dividend symbol fields collapsed into one `symbol`.

## D60 — Projections are pure functions in `observer_core`, cross-checked against the live ledger at every boundary

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Plan §2.2 specifies leaderboard/holdings/price-history
  as pure functions of "the recording up to sequence T" — the mechanism that
  makes live and replay one code path (§2.5) — and §2.6 demands the strongest
  test: projected state must equal what the REAL custody ledger said at the
  equivalent moment, not merely be self-consistent.
- **Decision:** Projections live in C++ (`observer_core`), replaying the exact
  production money rules: cash ± integer notional per trade side, holdings ±
  shares, dividends/relegation credits, valuation at last trade price seeded
  from the listing's opening price (LastTradeCache semantics), house excluded
  from the leaderboard but present in holdings. The harness, when asked
  (`SeasonConfig::ledger_truths`), captures ground truth at every gameweek
  boundary and after relegation settlement — `SeasonController::leaderboard`,
  `CustodyLedger::all_nonzero_positions`, per-account cash — and the capstone
  test requires projection == truth at every capture point. The dashboard's
  JavaScript re-implements the same single-pass projection for rendering; the
  C++ versions are the tested oracle that pins the semantics the JS mirrors.
- **Alternatives considered:** JS-only projections (nothing to test against
  the ledger in-process; the phase's central correctness claim would rest on
  eyeballing) — rejected. Comparing only the final state (misses mid-season
  divergence that later events cancel) — rejected for per-boundary capture.
  Snapshotting ledger state INTO the recording (state, not events — breaks
  the "derive everything by replay" discipline) — rejected.
- **Implementation:** `observer/projections.{hpp,cpp}`
  (`compute_leaderboard`, `compute_holdings`, `compute_cash`,
  `compute_price_history`, `trade_tape`, `gameweek_boundaries` over a shared
  one-pass `LedgerState`); `LedgerTruth` + `capture_ledger_truth` in
  `sim/season_simulator.{hpp,cpp}`; JS mirror in `web/observer.js`
  (`project()`).
- **Consequences:** Every simulated season now differentially tests the
  recording+projection layer against custody, the same way Phase 7 already
  tests fills against the shadow book and dividends against the oracle. The
  purity constraint (§4.1) is enforced by signature — projections take
  `(const SeasonRecording&, uint64_t)` and hold no state.
- **Metrics / result:** capstone §01: 8 bots × 10 gameweeks × (leaderboard +
  holdings + cash incl. house) equal at all 11 capture points — ~1,000
  assertions; unit tests pin the money math on a hand-built season including
  self-trades and the relegation write-off.
- **Deviates from plan:** No — this is §2.2/§2.6 as written, with the
  cross-check made continuous rather than spot-checked.

## D61 — The observer feed is a fourth, read-only-by-construction Beast stack with catch-up delivery

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Plan §2.3/3.1: the dashboard needs full-visibility
  data (account identities on every trade) that the public market-data feed
  deliberately never carries and the per-broker private stream must never
  leak — a new, explicitly separate access path, additive only.
- **Decision:** `server_observer` is a fourth io_context stack (D27 extended
  again), mirroring `server_marketdata`'s structure (concrete `WsExecutor`
  per D31, acceptor-close-on-strand per D33) but with two deliberate
  differences. (1) **Read-only by construction:** `ObserverServer` is handed
  ONLY the `SeasonRecording` — no `OrderRouter`, no `OutboundSink`, no ledger
  — so no code path from an observer connection can reach anything mutable;
  the protocol has zero inbound messages, and any frame a client sends
  closes that connection. It is deliberately NOT composed into
  `ExchangeServer`: the elevated endpoint exists only where a simulation or
  test explicitly constructs it. (2) **Catch-up delivery, not bounded-queue
  fan-out:** each connection remembers only `next_sequence_` and repeatedly
  reads slices from the recording (batched into `{"type":"events"}` frames),
  registering a listener before its first pass so an append between
  "caught up" and registration can't be a missed wake-up. D30's
  overflow-disconnect exists because transient market-data events are gone if
  unqueued; here the complete in-memory log IS the buffer, so a slow
  subscriber just reads older slices and nobody blocks the producer.
- **Alternatives considered:** Extending the market-data publisher with an
  "observer" subscription (entangles elevated access with the public path —
  precisely what §3.1 forbids); reusing D30's bounded queue (re-buffers an
  already-persistent log and disconnects spectators for no reason); serving
  completed recordings over HTTP from the same process (the dashboard loads
  the JSONL file directly — no process needed at all, §5.2).
- **Implementation:** `server/observer/observer_{connection,server}.{hpp,cpp}`;
  wired in `season_sim` behind `--observer-port` (serves during the run and
  after it, until Ctrl-C; `--record` writes the JSONL; `--pace-ms` slows the
  lock-step loop for humanly-watchable live viewing — presentation only,
  never synchronization, D57 unchanged).
- **Consequences:** Phase 6's privacy model is untouched for any future human
  broker; the read-only success criterion (§6.4) is a structural property
  plus a test, not a code-review promise. The recording outlives the season
  inside the process, so "watch live, then scrub" needs no mode switch.
- **Metrics / result:** `test_observer_server.cpp`: late-subscriber catch-up +
  live tail (gap-free, exact counts), multi-frame batching, two independent
  subscribers, inbound-frame-closes-intruder-only, clean stop mid-stream;
  capstone §03: a subscriber connected before gameweek 1 received exactly the
  full 6-bot season. All green under TSan.
- **Deviates from plan:** No — §2.3's `publish/subscribe` sketch became
  listener + catch-up reads, which is the same contract with the log as the
  buffer (recorded here).

## D62 — Dashboard: plain JS + one central state object + throttled renders; Chart.js via CDN

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Five panels and a scrub bar share one piece of state
  (plan §2.5): the current sequence number. Phase 4 deliberately cut charts
  (visualization wasn't its product); this phase's product IS visualization
  (§3.3), and §3.4 weighs a framework against project priorities.
- **Decision:** Stay no-build vanilla JS (Phase 4 precedent), with the
  discipline §3.4 prescribes made literal in code: one `state` object
  (`events`, `cursor`, `follow`, selections), every panel an independent
  render function over a single-pass `project(state.cursor)` view model, and
  a dirty-flag render loop capped at 10 Hz so frame rate is a setting, not a
  function of event arrival rate (§1.3/§4.2 — a full season arrives in about
  a second when tailing `season_sim` at full speed). Chart.js 4.4.1 (pinned
  CDN, UMD) draws the 20 sparklines, the club price chart and the bot
  net-worth chart; chart instances are created once per canvas and updated
  in place with animation off. Live and replay are literally one code path:
  "live" pins `cursor` to the newest event, the scrub bar unpins it. The
  page never calls `WebSocket.send` — receive-only by rule (§3.5), enforced
  server-side by D61. Completed seasons load client-side from the JSONL file
  (file input) with no server process at all.
- **Alternatives considered:** React/a framework (§3.4's own analysis:
  hand-rolled central state is the right size for five panels; revisit only
  if scope grows); hand-rolled SVG sparklines (§1.4 already scoped Chart.js
  as the tool — 20 axis-less line charts with events disabled are cheap);
  re-render per event (visibly freezes at fast-forward event rates — the
  exact failure §4.2 warns about).
- **Implementation:** `web/observer.{html,css,js}` layered on the existing
  `styles.css` palette; Chart.js canvases live in fixed-height
  `position:relative` boxes (Chart.js responsive mode re-measures its parent
  — an unconstrained parent grows without bound, caught in live browser
  verification).
- **Consequences:** Zero build step preserved; recordings are portable
  artifacts (§4.3's multi-season comparison stays a pure-frontend future
  feature); the JS projection must track `observer_core` if event semantics
  ever change — the C++ tests are the oracle for both.
- **Metrics / result:** Verified live in the browser: a 5,611-event
  38-gameweek recording loads and scrubs (GW1 shows period-correct
  leaderboard/prices vs GW38), and a paced live season streamed 3,615→5,553
  events with the dashboard pinned to latest, no console errors; sanitizer
  suites unaffected (frontend).
- **Deviates from plan:** No — §3.3/3.4 adopted as written.

## D63 — The market maker is a house-seeded, lock-step gateway client, not a privileged component

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** Phase 9 adds one always-on two-sided liquidity
  provider across all symbols (plan §2.1). §3.1 flags a collision: where does
  its inventory come from without a shorting exemption? §3.2/§4.1 require it be
  an ordinary client of the same gateway/custody/feed as everyone else, and
  §3.3 that it price from public information only.
- **Decision:** The MM signs up as a normal broker over the WebSocket gateway
  (its own `MarketMakerParticipant` in the season harness), starting with the
  same `$10k` as a bot, and **buys its opening inventory from each club's IPO
  ask** (`initial_inventory`) — seeded structurally long like the underwriter,
  with **no shorting exemption** (D47 untouched). Its `target_position` is a
  linear **glide from that seed down to zero** over the season as the primary
  market distributes out. It is driven by the SAME lock-step protocol as the
  bots (D57): every order previewed against its own shadow book before it is
  sent, every fill read by exact count, every cancel fenced by a portfolio
  round trip, and its engine's FIFO position/derived cash **cross-checked
  against the ledger echo every turn** (a bot gets the shadow book; the MM gets
  that *plus* an internal ledger-reconciliation check). It reads only the
  public tape (`on_trade` on every print), the public top-of-book aggregate,
  and the public fixture calendar — never ground truth, never early results
  (D56 extended). The one Phase 8 recording effect is that the MM appears as an
  ordinary `AccountCreated` broker whose trades name both account sides.
- **Alternatives considered:** A shorting exemption for one account (adds a
  special case to custody validation for exactly one account — §3.1 rejects it
  as more invasive and less realistic); an in-process MM with a backdoor to the
  router/engine for speed (violates §3.2/§4.1 and destroys what the sim can
  teach — the MM is where the temptation to cheat is strongest); merging into
  the existing `HouseClient` (the house is an in-process sink subscriber with
  no gateway session — reusing it would fork the lock-step protocol; a fresh
  gateway participant is cleaner and keeps the house untouched).
- **Implementation:** `sim/market_maker.{hpp,cpp}` (`MarketMakerEngine` +
  `FairValueModel`/`QuotingPolicy`/`OrderManager`/`PnlLedger`/`RiskManager`,
  pure — no Asio/Boost, in `sim_core`); `SeasonSimulator::MarketMakerParticipant`
  + `connect_and_sign_up_mm`/`seed_market_maker`/`mm_turn`/`mm_execute_*`/
  `read_mm_maker_fill` in `sim/season_simulator.cpp`; `kMarketMakerOwner = -2`
  and `best_bid_qty`/`best_ask_qty` on `ShadowBook`. Opt-in via
  `SeasonConfig::market_maker` (nullopt == the exact Phase 7/8 behavior), so
  pre-Phase-9 seasons reproduce byte for byte and the MM signs up AFTER the
  bots so their account ids are identical with or without it.
- **Consequences:** A simulated season now differentially tests the MM's whole
  order path too — its fills against the shadow book, its dividends against the
  oracle, its FIFO ledger against custody — the same way it already tests bots.
  Determinism is untouched: same seed reproduces the full MM P&L decomposition
  byte for byte.
- **Metrics / result:** `test_market_maker_season.cpp` MM01: two identical
  runs (canonical + MM canonical) equal, a different seed differs. A full
  38-gameweek 20-bot season: MM `session_pnl=284,340` (realized spread 36,853,
  inventory mark −3,338, dividends 250,825), ledger integrity ok, all three
  sanitizer presets green.
- **Deviates from plan:** No — §3.1's recommended house-seeded merger, realized
  as a seeded-long gateway client rather than literally editing `HouseClient`.

## D64 — Risk controls are constitutive: kill switch / limits / unwind built and tested before strategy tuning

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** §2.5/§3.4/§4.1 make the risk layer part of the MM's
  definition of correct behavior — "the single most transferable real-world
  lesson in this phase" — to be built first and tested as first-class
  functionality, never special-cased around after the strategy "works."
- **Decision:** `RiskManager` owns three controls, checked BEFORE any quote is
  produced each turn: (1) a **latching loss-limit kill switch** — when session
  P&L (realized + mark-to-market + dividends) crosses `-loss_limit`, `decide`
  cancels ALL resting orders everywhere and the engine refuses to quote until
  an explicit `restart()` (never an automatic resume); (2) **per-symbol
  `max_position`** feeding the bid-size headroom so the MM stops buying a symbol
  it is already max-long (the no-short rule bounds the sell side); (3) **global
  `max_gross_exposure`** capping Σ|position×mark|. Inventory is normally managed
  by the **skew** term nudging both quotes toward `target_position`; the taker
  **unwind** (§2.4) is the explicit, logged, counted exception — a position past
  `unwind_trigger_fraction × max_position` crosses the spread to sell down to
  `unwind_release_fraction`, and the engine cancels that symbol's quotes first
  so it takes rather than makes. `QuotingPolicy` (`desired_quotes`),
  `FairValueModel`, and the FIFO `PnlLedger` are **pure functions of their
  inputs** (§4.2), so every strategy/skew/window/risk output is an exact-value
  unit test with no scaffolding.
- **Alternatives considered:** An auto-resuming kill switch (defeats the point —
  a latched halt is what bounds a strategy bug); folding the unwind into the
  normal quoting loop as "very aggressive quotes" (the loop must not be able to
  slide into taking liquidity — it is a distinct, logged action); a stateful
  policy object (kills the pure-function testability §4.2 requires).
- **Implementation:** `RiskManager`/`OrderManager`/`PnlLedger`/`desired_quotes`
  in `market_maker.cpp`; all knobs in `MarketMakerConfig` (§3.5), loaded from
  `config/market_maker.json` (`load_market_maker_config`) — retuning is a value
  change, never a rebuild.
- **Consequences:** The kill switch and unwind are provably reachable and
  correct in isolation and in a full season; the `OrderManager` reconcile
  (the plan's "third or more of the effort") keeps queue position by leaving a
  quote alone when it is within `requote_tolerance_ticks` and still holds
  `refresh_remaining_fraction` of its size, and reconverges after a fill lands
  between passes (empty slot → re-placed) — no phantom orders, no double-counted
  position.
- **Metrics / result:** `test_market_maker.cpp` (26 cases): exact quote/skew/
  window outputs, reconcile under a mid-pass fill, kill-switch latch, FIFO P&L.
  `test_market_maker_season.cpp` MM05 (a 1-cent loss limit fires and halts all
  quoting), MM06 (a `max_position` below the seed forces logged taker unwinds),
  MM07 (a normal tuned season never trips the kill switch). Green under debug +
  ASan + TSan.
- **Deviates from plan:** No — §2.5/§3.4/§4.2 built as written, risk-first.

## D65 — Adverse selection is measured over the POST-result window, because belief isolation removes any pre-result edge

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** §2.6/§6.3 want the match-window state machine (§2.3)
  justified by an adverse-selection number that is "visibly worse" for a naive
  always-tight configuration. The plan's real-world framing marks trades "filled
  shortly BEFORE a result." But in this world (D56) beliefs are strictly
  isolated: no bot has an information edge before a result — everyone trades on
  priors until the whistle. A pre-kickoff mark therefore measures noise, not
  adverse selection, and (confirmed empirically) swamped the real signal.
- **Decision:** Mark a fill as adverse exactly when the MM is at an
  informational DISADVANTAGE, which in this world is the **IN_MATCH + POST_RESULT
  settling window** — after the whistle, when result-informed bots trade but the
  MM's EWMA fair value has not yet absorbed the new level. Marks are scored
  against the **re-converged price** once settling ends (enough post-result
  prints or a settle-round budget), then cleared per symbol. The defended
  (tuned) MM **pulls its quotes** through that window, so it holds zero adverse
  exposure by construction; the naive MM (`naive_windows()` — window responses
  off, everything else identical) keeps quoting at a stale fair and is measurably
  picked off. The A/B's liquidity metric is an **effective cost-to-cross** that
  penalizes every one-sided/empty observation, not an average spread over only
  the two-sided moments (a biased sample: without the MM a book is two-sided
  only when bots coincidentally tighten). Liquidity is sampled at each trading
  round's end, NOT at the gameweek close — at the close every symbol has just
  played and the MM has (correctly) pulled everything, so a close snapshot would
  miss its whole point.
- **Alternatives considered:** Keeping the plan's pre-kickoff mark window
  (measures pre-result noise here — there is no pre-result informed flow —
  observed to produce the wrong sign); average spread over two-sided moments
  only (biased toward the baseline's rare tight coincidences — observed to make
  the MM look *wider*); snapshotting liquidity at the gameweek close (systematic
  zero for the MM, which pulls post-result).
- **Implementation:** `MarketMakerEngine::adverse_marked` (in-match || settling);
  `PnlLedger::settle_adverse`; `GameweekStats::{two_sided_books,one_sided_books,
  spread_ticks_sum}` accumulated per round in `SeasonSimulator::trading_round`;
  effective-spread metric + penalty in `test_market_maker_season.cpp`.
- **Consequences:** Success criterion 3 becomes a clean, seed-robust A/B —
  tuned adverse is exactly 0 (no disadvantaged fills), naive is a net loss. The
  JS/observer semantics are unaffected (the MM is just another broker there).
- **Metrics / result:** MM04 (tight-spread config so the result impact bites
  through the spread): across seeds 42/7/99/123, tuned adverse `= 0`, naive
  `−144…−338`. MM02 headline A/B (seed 42, with vs without the MM): two-sided
  fraction `0.24 → 0.80`, effective cost-to-cross far lower with the MM,
  total trades not lower. The committed config's defended full season shows
  adverse `= 0`.
- **Deviates from plan:** Yes, deliberately — §2.6's mark window is moved from
  pre-result to post-result to match this world's information structure (§3.3),
  and the spread metric is made penalty-weighted; the *intent* (measure the
  state machine's value; naive visibly worse) is met exactly.

## D66 — Phase 9 library placement: MM decision core in sim_core, harness shell in sim_runner

- **Status:** Decided · **Date:** 2026-07-02
- **Context / problem:** §5.1 adds no build dependencies. The MM splits, like
  every phase before it (D20), into pure logic and the transport that drives it.
- **Decision:** The MM's whole decision core — fair value, quoting policy,
  order manager, P&L, risk, fixture calendar, config loader — lives in
  **`sim_core`** (`market_maker.{hpp,cpp}`): pure computation over custody types
  with no Asio/Boost, so its 26 exact-value unit tests join the fast
  dependency-light `unit_tests`. The config loader reuses `sim_core`'s existing
  transitive `nlohmann_json` (via `custody`) — no new link. The transport shell
  (`MarketMakerParticipant`, the interleaved heartbeat + touched-symbol reactive
  turns, the shadow-book-verified execute path, the maker-fill dispatch that now
  routes a bot taker to the MM's own socket when `maker_owner == -2`) lives in
  **`sim_runner`** beside the `SeasonSimulator` it extends, and the season
  capstone joins `server_tests`. `season_sim` gains `--mm`, `--mm-config`,
  `--mm-naive`.
- **Alternatives considered:** A separate `market_maker` library (needless — it
  is decision logic that belongs with the other bot models in `sim_core`);
  putting the engine in `sim_runner` (would force its pure unit tests into the
  slow networked `server_tests` for no reason).
- **Implementation:** `src/sim/CMakeLists.txt` (+`market_maker.cpp` in
  `sim_core`); `tests/CMakeLists.txt` (+`sim/test_market_maker.cpp` in
  `unit_tests`, +`server/sim/test_market_maker_season.cpp` in `server_tests`);
  `config/market_maker.json`.
- **Consequences:** No environment change (§5.1 held); the MM's order traffic
  (≈3,300 quote messages a 38-gameweek season, the majority of all messages —
  §5.2) exercises the Phase 2 concurrency layer under load, TSan-clean.
- **Metrics / result:** unit_tests 219 cases, server_tests 103 cases, green
  under debug + ASan + TSan after the phase.
- **Deviates from plan:** No — §5.1/D20 split applied unchanged.

## D67 — Position sign was already free; the conservation invariant needed no rework

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §2.1 says "`Position.qty` becomes signed." Before
  touching anything, the codebase needed checking against that assumption.
- **Decision:** `custody::Shares` was already `std::int64_t` (signed) since
  Phase 6, "so a negative share count is a *detectable* value" (D41's own
  words) — Phase 10 makes zero changes to the position model itself. The one
  real gap was a companion check: `CustodyLedger::integrity_check` sums signed
  `Shares` per account (not counts), so it already balances correctly with
  negative positions in play — confirmed by reading it, not assumed — but
  nothing yet asserted the NEW margin bookkeeping (short_liability) was
  self-consistent with those same signed positions.
- **Alternatives considered:** None — this is a confirmation, not a choice.
  Recorded anyway because a future maintainer reading "Position.qty becomes
  signed" in the plan would otherwise reasonably expect a `Position`/`Shares`
  diff in this phase and not find one.
- **Implementation:** No change to `include/exchange/custody/types.hpp`. New
  companion check: `custody::margin_consistency_check` (free function,
  `margin_engine.hpp`/`.cpp`) — asserts Σ `MarginEngine`-tracked
  `short_liability` equals Σ over the ledger's own negative positions × current
  price, to the cent.
- **Consequences:** The Phase 6 conservation law (`issued == house_remaining +
  Σ broker holdings`) and its test suite carry forward completely unmodified;
  Phase 10 only adds a second, independent invariant alongside it.
- **Metrics / result:** `tests/server/custody/test_margin_engine.cpp` case 07
  proves the check isn't a tautology (fails when an account's short is never
  reported to the engine); exercised continuously in the season capstone.
- **Deviates from plan:** No.

## D68 — `try_reserve_shares` replaced by one atomic `try_reserve_sell`, not a two-call pair

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §2.2 replaces the flat "reject any sell beyond
  holdings" rule with a three-way branch: accept unconditionally (still
  long/flat), or gate on initial margin AND the aggregate short-interest cap
  (§3.2) when the sell would go negative. All three checks read/mutate shared
  ledger state that must not race across concurrent submissions.
- **Decision:** One method, `CustodyLedger::try_reserve_sell`, replaces
  `try_reserve_shares` outright and performs the resulting-position check,
  the initial-margin check, and the short-interest-cap check inside a single
  `mutex_` acquisition, returning a `ReserveOutcome` enum (`Ok`,
  `ShortingDisabled`, `InsufficientMargin`, `ShortInterestCapExceeded`).
  `ShortingDisabled` is returned unconditionally when the caller passes null
  `PriceOracle`/`MarginConfig` pointers, reproducing the exact pre-Phase-10
  behavior for any deployment that hasn't opted in (`BrokerageContext::
  margin_config` defaults to `nullptr`).
- **Alternatives considered:** `try_reserve_shares` (unchanged) plus a sibling
  `try_open_short` for the negative-resulting case — rejected: two separate
  lock acquisitions reopen exactly the cross-account TOCTOU that motivated the
  original atomic design (D-unnamed, Phase 6 short-sell prevention) — a second
  account's concurrent short-open between the two calls could push aggregate
  short interest over the cap without either call observing the other.
- **Implementation:** `include/exchange/custody/custody_ledger.hpp`/`.cpp`
  (`ReserveOutcome`, `try_reserve_sell`, private `equity_locked` and
  `aggregate_prospective_short_excluding_locked` helpers — both iterate the
  UNION of `positions_` and `reserved_` keys per account/symbol, not
  `positions_` alone, since an in-flight short-opening reservation has no
  `positions_` entry until it fills). Caller:
  `src/server/orderentry/order_entry_connection.cpp::handle_new_order` maps
  the outcome to `insufficient_shares` / `insufficient_margin` /
  `short_interest_cap_exceeded`.
- **Consequences:** Every future short-adjacent check (bot headroom estimate,
  MM risk sizing) must reuse this same lock-free-of-races arithmetic rather
  than re-deriving it (see D72).
- **Metrics / result:** `tests/server/custody/test_custody_ledger.cpp` cases
  09-16, including an explicit concurrent cross-account TOCTOU regression
  (case 15); green under debug/ASan/TSan.
- **Deviates from plan:** No — realizes §2.2/§3.2 as one mechanism, which the
  plan left open-ended on implementation shape.

## D69 — MarginEngine re-marks synchronously from three event hooks, never scheduler polling

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §2.3 requires "continuous (or at least frequent)"
  mark-to-market. The season simulator's D57 discipline explicitly forbids
  polling/sleeping as a synchronization mechanism, and §5.2 asks for
  event-driven recomputation ("only accounts holding the symbol that just
  traded"), not a periodic full scan.
- **Decision:** `MarginEngine` exposes exactly three mutating entry points —
  `on_position_changed`, `on_price_update`, `on_dividend_paid` — each called
  synchronously, on the caller's own thread, from the real causal event
  (gateway fill delivery, every trade print, the dividend engine's payout).
  Breach detection is latched (`breached_` set): a handler fires once per
  breach episode, not on every subsequent recheck while still breached, with
  an optional simulated-clock grace window (`MarginConfig::grace_window_s`,
  default 0 = immediate) tracked via a caller-supplied `now_s`, never wall time.
- **Alternatives considered:** A tick driven off `Scheduler`'s clock —
  rejected: margin-call timing would depend on tick granularity instead of the
  exact triggering event, and every tick would need to scan every account
  rather than just the ones a specific price move actually affects.
- **Implementation:** `include/exchange/custody/margin_engine.hpp`/`.cpp`. The
  per-symbol shorting-accounts reverse index (`shorts_by_symbol_`) is a
  `std::set`, not `unordered_set` — iterating it decides which accounts to
  recheck and in what order a burst of breaches fires, a decision path under
  D55's "never iterate an unordered container" rule.
- **Consequences:** A season replay reproduces breach/liquidation event
  ordering byte-for-byte even when multiple accounts breach on the same tick.
- **Metrics / result:** `tests/server/custody/test_margin_engine.cpp` (11
  cases: tick-by-tick tracking, latch-fires-once, scoping via a call-counting
  spy oracle, grace-window resolve/expire, cap-aware headroom); green under
  debug/ASan/TSan (MarginEngine is a mandatory TSan-gate component, touched
  from multiple `SymbolEngineActor`/gateway-strand threads).
- **Deviates from plan:** No.

## D70 — LiquidationExecutor is a genuine gateway client via `on_behalf_of`, never a router bypass

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §3.1 requires the forced-liquidation actor to be
  "privileged in *authority*, not in *access path*" — submitting through the
  same gateway as everyone else. `HouseClient` (the codebase's only existing
  precedent for an in-process trading participant) does the opposite: it
  registers directly on `OrderRouter`/`OutboundSink`, bypassing
  `OrderEntryWsConnection` entirely.
- **Decision:** `LiquidationExecutor`'s transport is a real, authenticated WS
  gateway session — the SAME session type a browser or a Phase 7 bot uses —
  authenticated as a new reserved `LIQUIDATOR_ACCOUNT` (id 2) via an
  out-of-band token (`Application`-generated at construction, exposed via
  `liquidator_token()`, checked in `handle_authenticate` BEFORE falling through
  to `AccountRegistry` — it is not a broker and never goes through signup).
  Orders it submits carry a new `on_behalf_of` field; the gateway honors it
  ONLY when the submitting session's own `account_id_ == LIQUIDATOR_ACCOUNT`,
  rejecting (`unauthorized_on_behalf_of`) any other session that sets it —
  defense in depth, not client trust. `on_behalf_of` lives in the WS-only
  `GatewayRequest` wrapper (`gateway_codec.hpp`, parsed alongside
  `client_tag`), deliberately NOT added to the shared `NewOrderMessage`/
  `protocol_codec` — the plain-TCP path and its codec are completely
  untouched, mirroring D36's `client_tag` precedent exactly.
- **Alternatives considered:** A `HouseClient`-shaped direct-router
  participant — rejected outright by §3.1's own framing; would make forced
  liquidation privileged in BOTH authority and access path, eroding exactly
  the boundary D63 already drew for the market maker ("no backdoor to the
  router/engine").
- **Implementation:** `include/exchange/custody/types.hpp`
  (`LIQUIDATOR_ACCOUNT`); `AccountRegistry`'s `next_id_` now starts at
  `LIQUIDATOR_ACCOUNT` so real broker ids begin at 3; `BrokerageContext`
  gains `margin_config`/`margin_engine`/`liquidator_token`;
  `OrderEntryWsConnection::OrderMeta` gains `target_account` (defaults to the
  submitter, overridden for the liquidator), threaded through
  `try_reserve_sell`, `release_reservation`, `attribute_fill`, and the
  portfolio-push gate in `deliver()`. Decision core:
  `include/exchange/custody/liquidation_executor.hpp`/`.cpp`
  (`BestAskOracle`, `LiquidationOrder`, `LiquidationExecutor`) — pure,
  transport-agnostic, mirroring D66's MM split (decision core in `custody`,
  transport shell — `SeasonSimulator::LiquidationParticipant` — in
  `sim_runner`).
- **Consequences:** Any future privileged actor this project ever needs must
  clear the same bar: a reserved account id, validated server-side, submitting
  through the unmodified normal path — never a second `HouseClient`-style
  exception.
- **Metrics / result:** `tests/server/orderentry/test_gateway_codec.cpp`
  (on_behalf_of round-trip), `test_gateway_brokerage.cpp` cases 06-09
  (unauthorized rejection, correct attribution, wrong-token auth failure,
  insolvent-account rejection), `tests/server/custody/
  test_liquidation_executor.cpp` (5 cases: largest-liability-first, no-op when
  not breached, thin-book decline, insolvency floor, mid-liquidation
  non-marking); green under debug/ASan/TSan.
- **Deviates from plan:** No — realizes §3.1 exactly as specified.

## D71 — Shorts pay dividends unconditionally; the lock-window arbitrage is closed

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §2.5/§3.3: without a short paying the dividend it
  avoided receiving, shorting across a gameweek lock would be systematically
  free money, and Phase 7's fundamentalist bots would find and exploit the
  pattern via P&L even without being designed to look for it.
- **Decision:** `DividendEngine::pay`'s credit guard changes from `credit > 0`
  to `credit != 0` — `notional_cents(dps, row.qty)` is already negative for a
  negative locked `qty` (since `dps` is never negative), and
  `CustodyLedger::credit_cash` already applies a signed amount unconditionally,
  so no ledger change was needed, only dropping the guard that silently
  no-op'd it. Dividend-per-share itself remains floored at zero (D53,
  unchanged). A payout-induced margin breach is re-checked synchronously
  inside `pay()`, after every row's credit/debit has landed, via the same
  `MarginEngine::on_dividend_paid` hook (D69).
- **Alternatives considered:** None seriously — §3.3 states this as a
  requirement, not a choice, precisely because the alternative (shorts skip
  the dividend) breaks zero-sum symmetry around every dividend event.
- **Implementation:** `src/custody/dividend_engine.cpp::pay`;
  `DividendEngine` constructor gains a nullable `MarginEngine*` (default
  `nullptr`, set post-construction via `set_margin_engine` — see D74's note on
  `Application`'s member-declaration-order constraint).
- **Consequences:** The dividend engine is now a legitimate trigger for
  forced liquidation, not just price moves — the season harness calls
  `process_liquidations()` immediately after each gameweek's payout, not only
  after trading rounds.
- **Metrics / result:** `tests/server/custody/test_dividend_engine.cpp` cases
  07-09: short-at-lock debit is exact, the lock-window arbitrage regression
  (short before lock, cover after payout, same price ⇒ net P&L is exactly
  `-dividend`, never a free ride), and a payout-induced breach fires
  synchronously inside `pay()`.
- **Deviates from plan:** No.

## D72 — Naked shorting with an aggregate cap; the bot/MM headroom estimate must respect both gates

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §3.2 chooses a per-symbol aggregate short-interest
  cap over a borrow/lend market. §4's Phase 7 amendment separately requires
  bots to have "minimal margin-awareness... or they'll spam rejected orders."
  Building the awareness estimate surfaced a real bug worth recording.
- **Decision:** The cap (Σ|short positions| ≤ `short_interest_cap_fraction` ×
  issued shares) is checked atomically inside `try_reserve_sell` alongside
  initial margin (D68) — no separate gate, no borrow/lend layer. The reusable
  headroom estimate bot shells and the MM's `RiskManager` use to size orders
  (`custody::max_additional_short`) MUST take the minimum of the
  margin-implied headroom and the cap-implied headroom, not margin alone — an
  initial version that checked only margin let a real bot compute "plenty of
  headroom," submit, and get legitimately rejected
  (`short_interest_cap_exceeded`) by the gateway's cap check, which the season
  harness's `execute_order` (pre-Phase-10) treated as an unconditionally fatal
  shell defect and crashed the run. Fixed in two places: the headroom
  function now also reads `ledger.issued()`/`ledger.short_interest()`, AND the
  harness now treats `short_interest_cap_exceeded` and `insufficient_margin`
  specifically as legitimate, non-fatal outcomes (a genuinely shared,
  cross-account resource that a point-in-time client-side estimate can
  legitimately race against and lose) — every other reject reason remains a
  fatal shell-defect signal.
- **Alternatives considered:** A full borrow/lend market with per-symbol
  locate/fees — explicitly out of scope (§1.3/§3.2): the aggregate cap
  delivers the same protective function (bounding how crowded a short can get)
  at a fraction of the complexity, and is a legitimate future project, not a
  Phase 10 prerequisite.
- **Implementation:** `include/exchange/custody/margin_engine.hpp`/`.cpp`
  (`max_additional_short` free function); `src/sim/season_simulator.cpp`
  (`execute_order`/`mm_execute_order` now `recv()` the raw response and branch
  on reject reason rather than unconditionally `expect("ack")`).
- **Consequences:** Any future client-side sizing heuristic against a shared
  gateway-enforced cap must budget for this same class of legitimate race —
  it is not something a smarter estimate can fully eliminate.
- **Metrics / result:** `tests/server/custody/test_margin_engine.cpp` case 12
  (cap-awareness); `tests/sim/test_market_maker.cpp` (RiskManager cross-check
  against the same formula); the season-scale bug was caught by
  `test_short_squeeze.cpp` crashing before the fix and running clean after.
- **Deviates from plan:** No.

## D73 — Insolvency is a defined, latched terminal state; the harness skips a turn rather than crash

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §2.4: "if liquidation completes and equity is still
  negative... the account is marked insolvent" — a defined outcome, not an
  undefined one, and explicitly "a *feature* for the game." The gateway
  already rejects any order from a frozen market; an insolvent account needs
  the analogous standing rejection.
- **Decision:** `MarginEngine::mark_insolvent`/`is_insolvent` is a simple
  latch (an `insolvent_` set, membership-tested, never iterated) with no path
  back. `LiquidationExecutor::on_fill_settled` marks it exactly when
  `short_liability == 0 && equity < 0` after a liquidation pass completes. The
  gateway's `handle_new_order` rejects any new order from an insolvent
  account (`account_insolvent`) the same way it already does for a frozen
  market. Since the season harness's `execute_order`/`mm_execute_order` treat
  any unexpected reject as fatal, `SeasonSimulator::take_turn`/`mm_turn` check
  `is_insolvent` FIRST and skip the turn entirely (return an empty decision)
  rather than ever attempting an order the gateway would refuse.
- **Alternatives considered:** Clamping net worth at zero, or silently
  resetting the account — rejected: both would hide a real, meaningful
  failure state the plan explicitly wants visible on the final leaderboard.
- **Implementation:** `include/exchange/custody/margin_engine.hpp`/`.cpp`;
  `src/server/orderentry/order_entry_connection.cpp::handle_new_order`;
  `src/sim/season_simulator.cpp::take_turn`/`mm_turn`.
- **Consequences:** "Going bust" is now a real, terminal, ledger-visible
  outcome a season can produce — future leaderboard/report code must not
  assume every account's net worth is recoverable or non-negative.
- **Metrics / result:** `tests/server/custody/test_liquidation_executor.cpp`
  case 04 (insolvency floor after a bad-price cover); `test_gateway_brokerage.
  cpp` case 09 (gateway rejection); exercised opportunistically (not
  required) by the squeeze capstone.
- **Deviates from plan:** No.

## D74 — Forced liquidation is a new lock-step participant tier, processed at round boundaries only

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** The season harness's determinism (D57) rests on
  strict single-action-in-flight lock-step. Forced liquidation introduces a
  genuinely new trigger (a margin breach) that can fire from deep inside an
  arbitrary bot's or the MM's own fill-processing call chain — submitting a
  competing order from a different gateway session at that exact moment would
  violate the one-action-in-flight invariant.
- **Decision:** `MarginEngine::set_breach_handler` only ENQUEUES the account
  (`pending_liquidations_`, an ordered `std::set` — D55: a decision path) and
  records the `MarginCall` event; it never submits anything itself.
  `SeasonSimulator::process_liquidations()` drains that queue at well-defined
  lock-step boundaries only — after every `trading_round` call (both the
  pre-match and post-result rounds) and again immediately after each
  gameweek's dividend payout — never interleaved mid-turn. For each pending
  account it loops `next_order`/submit/`on_fill_settled` until the account is
  no longer breached OR the book is too thin to act on right now; because
  `MarginEngine`'s own breach latch (D69) won't re-fire while still breached,
  the harness itself (not a re-fired handler) is what remembers to retry a
  thin-book stall on the NEXT round rather than treating it as resolved. A
  liquidation order's resting remainder (a marketable limit that doesn't fully
  cross) is cancelled immediately within the same lock-step action rather
  than left resting — avoiding the need for any OTHER participant (a bot, the
  MM) to ever special-case crossing it. A new shadow-book owner tag,
  `kLiquidatorOwner`, exists purely so a violation of that "never observed as
  a maker" invariant fails loudly (a thrown error) instead of silently
  misattributing the fill to the house.
- **Alternatives considered:** Submitting immediately from inside the breach
  handler — rejected outright: the handler fires synchronously from
  arbitrary, deeply-nested call sites (a fill's attribution, a price tick's
  re-mark, a dividend payout), any of which could be mid-way through another
  participant's own expected-fill reads.
- **Implementation:** `include/exchange/sim/season_simulator.hpp`
  (`LiquidationParticipant`, `ShadowBookAskOracle`, `pending_liquidations_`,
  `recorded_insolvent_`); `src/sim/season_simulator.cpp`
  (`connect_and_authenticate_liquidator`, `process_liquidations`,
  `liquidation_execute_order`, `sync_target_portfolio`). The fill itself is
  attributed to the target account (not the liquidator) via the existing
  `on_behalf_of`/`target_account` path (D70); the harness's own tracked view
  of the target's cash/positions is refreshed via an explicit `get_portfolio`
  round trip on the TARGET's own idle session, since the fill notification
  itself lands on the liquidator's socket (it owns the order at the router
  level), never the target's.
- **Consequences:** Any future new participant type this project adds must
  either fit the existing per-turn lock-step slots or define its own
  boundary-only processing pass exactly like this one — never react
  mid-action.
- **Metrics / result:** The full `tests/server/sim/test_short_squeeze.cpp`
  capstone (cascading margin calls + forced liquidations across a real
  season, `ledger_integrity_ok` true throughout, byte-for-byte reproducible);
  green under debug/ASan/TSan including the existing general season capstone
  and MM-season capstone re-run with Phase 10 present.
- **Deviates from plan:** No — realizes §2.3/§2.4's mechanics inside the
  lock-step constraint the plan's §3.4/D57 already imposed.

## D75 — Observer events extended additively: MarginCall, ForcedLiquidation, Insolvency

- **Status:** Decided · **Date:** 2026-07-03
- **Context / problem:** §4's Phase 8 amendment: "two new event types flow
  into the season recording and dashboard... margin calls and forced
  liquidations... no structural changes, the event-log architecture absorbs
  new event types by design."
- **Decision:** Three new `SeasonEventType` values (`MarginCall`,
  `ForcedLiquidation`, `Insolvency`), reusing existing optional `SeasonEvent`
  fields where semantically identical (`trade_price`/`trade_qty` for a
  liquidation fill, `account_id`) plus two genuinely new ones (`equity`,
  `short_liability`) that no existing field fit. `MarginCall` is recorded
  directly from `MarginEngine`'s breach-handler callback rather than through a
  separate verification step — that callback already runs synchronously on
  the harness's own orchestrator thread against real, already-correct live
  ledger state (there is no shadow prediction to verify a margin computation
  against, unlike a fill), satisfying D59's "harness's own thread, at an
  already-verified observation point" without inventing a new mechanism.
  `ForcedLiquidation`'s actual cash/share movement is a separate, ordinary
  `Trade` event (buyer/seller already identified there); `LedgerState::apply`
  (projections.cpp) treats all three new types as pure annotations with no
  ledger mutation of their own.
- **Alternatives considered:** A parallel "risk event" log, decoupled from
  `SeasonRecording` — rejected: would give the dashboard two scrub-position
  concepts instead of one, exactly the fragmentation D59 already avoided.
- **Implementation:** `include/exchange/observer/season_event.hpp`/`.cpp`
  (three enum values, two fields, three factory functions);
  `src/observer/season_event_codec.cpp` (type name round-trip);
  `src/observer/projections.cpp` (`LedgerState::apply`'s switch, additive
  no-op cases).
- **Consequences:** The optional short-interest-per-club dashboard panel
  §4/Phase 8 also mentions ("the exactly view that makes an emerging squeeze
  visible before it pops") is not yet built — left as a genuinely optional,
  cosmetic follow-up per the plan's own wording, not a gap in the recording
  itself (the data needed for it is already fully present in the log).
- **Metrics / result:** `tests/observer/test_season_event_codec.cpp` (3 new
  round-trip cases); exercised live by the squeeze capstone's event-sequence
  assertions.
- **Deviates from plan:** No.

## D76 — The economy becomes closed: a ledger-owned DividendPool funded by a transaction fee + IPO diversion, drained by pool-funded dividends

- **Status:** Decided · **Date:** 2026-07-03 · **Phase:** 11
- **Context / problem:** Phase 11 §1.2/§3.2: dividends were "unfunded new
  money" — credited from nowhere every gameweek, floored at zero, with no
  offsetting outflow, so total system cash strictly increased forever. Combined
  with trend-following bots that is a textbook positive-feedback "only-up" loop.
  The fix is to reclassify the money layer from an *open* economy to a *closed*
  one: cash only ever MOVES between accounts and a shared pool.
- **Decision:** A single system-level `DividendPool` (one `Cents balance`) owned
  by the `CustodyLedger`, so every movement into/out of it is under the ledger's
  one mutex and the closed-economy invariant is atomically checkable. Three
  funding paths, all conserving: (1) a flat transaction fee charged to **each
  side** of every fill inside `apply_account_fill` (the exact point Phase 6
  already settles a fill), (2) a configured fraction of the house's IPO-sale
  proceeds diverted on its sell fills, (3) short-side dividend pay-in-lieu (D71)
  routed here rather than an unspecified sink. Long dividends are paid FROM the
  pool. Rates are integer basis points (`EconomyConfig`, `bps_amount`) so money
  stays exact (golden rule 1). The whole thing is one master switch
  (`pool_funded_dividends`); default off reproduces pre-Phase-11 behavior
  byte-for-byte, so every existing test/caller and any un-opted-in deployment is
  unaffected. The `DividendEngine`, `CustodyLedger`, `Application`, and
  `SeasonSimulator` all thread `EconomyConfig` through with all-zero defaults.
- **Alternatives considered:** Separate fee and pool toggles (per the §2.4
  calibration wording) — rejected in favor of §3.3's explicit "one mechanism,
  two purposes": the fee that dampens momentum-chasing IS the fee that keeps the
  pool solvent. Direct price manipulation (ex-dividend markdowns, resets) —
  ruled out by §3.1 as violating Phase 1's matching-engine-is-the-only-price
  principle.
- **Implementation:** `include/exchange/custody/config.hpp` (`EconomyConfig`,
  `DividendPool`, `dividend_per_share` free fn); `custody_ledger.{hpp,cpp}`
  (`settle_dividend`, `dividend_pool_balance`, `total_system_cash`,
  `apply_fee_and_diversion_locked`); `dividend_engine.cpp` (pool-aware `pay`);
  `persistent_store.hpp` + `sqlite_store.{hpp,cpp}` (a `meta` k/v row so the pool
  survives restart); `application.{hpp,cpp}`; `config_loader` +
  `config/economy.json`.
- **Consequences / result:** A seeded A/B on the real 20-club season flips the
  performance-price correlation from **−0.19 to +0.45** with the pool funded and
  the fleet rebalanced; the closed-economy invariant (`total_system_cash` ==
  initial allocation) holds to the cent at every gameweek boundary
  (`SeasonReport::cash_conserved`). Tests: `test_dividend_pool.cpp` (6 cases),
  `test_market_balance_season.cpp` (3), `asan`+`tsan` green (the pool is mutated
  from gateway strands + actor threads, same position as `CustodyLedger`).
- **Deviates from plan:** Yes, in the haircut branch — see D77.

## D77 — Pool-funded payout: collect shorts first, then pay longs with a conservation-exact pro-rata haircut

- **Status:** Decided · **Date:** 2026-07-03 · **Phase:** 11
- **Context / problem:** §2.2's payout pseudocode, when the pool can't cover the
  gameweek's long dividends, says `ratio = pool/total_owed; pay owed×ratio; set
  pool = 0` and *separately* collect shorts. Implemented literally with shorts
  present, `total_owed = total_long − total_short`, so `owed × pool/total_owed`
  pays out MORE than the pool holds (since `total_long ≥ total_owed`) — breaking
  both the "pool never negative" guarantee and the closed-economy conservation
  invariant that is a hard success criterion (#4).
- **Decision:** A two-phase payout that is provably conserving and non-negative:
  (1) collect every short's pay-in-lieu INTO the pool first (raising the balance
  it will read), (2) read the pool once and pay longs from it — in full if it
  covers the bill, else each row floored at `owed × pool / total_long_owed`. The
  haircut denominator is `total_long_owed` (not `total_owed`), so Σ payouts ≤
  pool exactly; in the no-shorts case this equals the plan's formula. The
  season harness's independent dividend oracle
  (`settle_gameweek_dividends`) reconstructs the identical haircut from the
  pool balance captured before the payout tick plus the gameweek's short
  collections, so every credited cent is still differentially verified against
  the engine, and recorded `Dividend` events carry the ACTUAL (haircut) amount
  so the observer projections reconcile to the ledger.
- **Alternatives considered:** Weakening the harness oracle to only check
  conservation rather than per-account cents — rejected: Phase 7's continuous
  differential test is worth preserving; replicating the haircut keeps it exact.
- **Implementation:** `src/custody/dividend_engine.cpp` (`pay`);
  `src/sim/season_simulator.cpp` (`settle_gameweek_dividends` + `pool_before`
  capture in `run`).
- **Metrics / result:** `test_dividend_pool.cpp` case 14 (engineered haircut,
  pool → 0, conservation to the cent); season capstone confirms the real
  seasons stay in a stable pool band, no haircuts under the default rates.
- **Deviates from plan:** Yes — the haircut ratio denominator and phase ordering
  correct §2.2's pseudocode so conservation holds with shorts present.

## D78 — Cash distribution and archetype rebalance are opt-in, single-variable knobs; market-balance metrics are pure recording projections

- **Status:** Decided · **Date:** 2026-07-03 · **Phase:** 11
- **Context / problem:** §2.3 (cash distribution), §2.4/§4 (archetype
  population rebalance), and §1/§2.5 (the diagnostic metrics + two dashboard
  panels) all need to be individually attributable in the calibration A/B, and
  must not perturb pre-Phase-11 reproduction.
- **Decision:** (1) Cash distribution: `broker_cash_market_cap_fraction` sets
  aggregate broker cash to a fraction of opening market cap (targeting the
  "more dollars than share supply" imbalance directly), and
  `cash_lognormal_sigma` draws each broker's cash from a seeded log-normal
  centered on that average (mean-preserving `exp(σZ − σ²/2)`, always positive),
  delivered via a per-signup schedule on the `AccountRegistry` — every actual
  grant flows into `AccountCreated.starting_cash`, so the conservation baseline
  stays correct automatically. (2) The rebalanced fleet is a configurable
  `archetype_cycle` (`balanced_archetype_cycle()`: weighted to
  fundamentalist/contrarian/skeptic, one momentum, no permanently-long
  biased_fan); empty default = the pre-Phase-11 cycle. Both default off so
  seasons reproduce byte-for-byte and each is a clean single-variable toggle.
  (3) The four metrics (breadth, performance-price correlation, archetype
  return dispersion, fundamentalist engagement) are pure projections over the
  `SeasonRecording` in `observer_core` (`season_metrics.{hpp,cpp}`), with
  archetype identity parsed from the recorded account name — no side channel
  into the fleet. Two new dashboard panels (pool-over-time line, performance-vs-
  price scatter) are ordinary Phase-8-pattern projections; the JS mirrors the
  tested C++ money rules (D62), including the fee/diversion split, recording the
  exact per-side `fee`/`pool_diversion` on each `Trade` event so the browser and
  the ledger agree.
- **Implementation:** `season_simulator.{hpp,cpp}`, `archetypes.{hpp,cpp}`,
  `account_registry.{hpp,cpp}`, `application.{hpp,cpp}`; `season_metrics.*`,
  `projections.*` (pool tracking, `compute_pool_balance`, `pool_history`);
  `season_event.*`/codec (`fee`, `pool_diversion`, `pool_balance` fields);
  `web/observer.{html,js}`; `season_sim_main.cpp` (`--economy[-config]`,
  `--balanced`, `--cash-fraction`, `--cash-sigma`, `--metrics`).
- **Metrics / result:** `test_season_metrics.cpp` (4 cases); the CLI `--metrics`
  prints the Section 1 diagnostics from the same recording the dashboard
  renders. A/B (seed 7, 20 clubs): correlation −0.19 → +0.45, trades 823 → 1255,
  leaderboard shifts from momentum-topped to fundamentalist/skeptic-topped.
- **Deviates from plan:** No.

## D79 — Underwriter and market maker are two accounts with two objectives; the underwriter's IPO ask is a bounded stabilization window ending in treasury

- **Status:** Decided · **Date:** 2026-07-03 · **Phase:** 12
- **Context / problem:** Phase 9 had the market maker seeded long like the
  underwriter and gliding that inventory to zero -- one participant trying to
  both distribute IPO inventory and run a neutral quote. The house, meanwhile,
  rested its whole IPO ask statically all season: a permanent supply wall that
  pinned price discovery. Two conflicting jobs, done by overlapping mechanisms,
  neither well.
- **Decision:** Split the roles cleanly. The house is the underwriter, with a
  bounded stabilization window: for the first N gameweeks it reprices its ask
  down a declining schedule (clamped to stay strictly above the best bid, so it
  is always a maker and never crosses into unpredicted taker fills); at the
  window close it retires any unsold inventory to inert treasury -- withdrawn
  from the book, kept in the house account so the share-conservation invariant
  still holds, but excluded from float. No standing wall past the window. The
  reprice/retire is driven by the harness at quiet gameweek boundaries (no
  orders in flight), so the cancel + re-post enqueues strictly before the
  round's first bot order and the shadow book mirrors it deterministically --
  the lock-step protocol and byte-for-byte reproduction are preserved. Treasury
  conversion, not a TWAP drip: a drip just recreates a smaller wall.
- **Alternatives considered:** Gradual liquidation of the remainder (rejected --
  reintroduces the wall in miniature); giving the house a WS gateway session
  like a bot (rejected -- it is in-process and only ever a maker, so a
  harness-driven reprice at a fenced boundary is simpler and needs no new
  socket-reading machinery). ShadowBook::withdraw_owner handles the one order
  whose wire id may still be unlearned.
- **Implementation:** `house_client.{hpp,cpp}` (reprice/retire + symbol->order
  map); `application.hpp` (delegating accessors); `shadow_book.{hpp,cpp}`
  (withdraw_owner); `season_simulator.{hpp,cpp}` (underwriter_step, treasury
  tracking); `season_sim_main.cpp` (--stabilization-window/-decline). Off by
  default (static ask preserved), so pre-Phase-12 seasons reproduce byte for
  byte.
- **Metrics / result:** `test_underwriter_stabilization.cpp` (treasury at the
  boundary, disabled == no treasury, byte-for-byte reproduction) +
  `test_shadow_book.cpp` (withdraw_owner). `tsan`-clean (the house reprice now
  routes from the harness thread). Full 38-gw run: unsold inventory retires to
  treasury, no persistent wall.
- **Deviates from plan:** No -- supersedes Phase 9's §3.1 merge, as the plan's
  §3.1/§4 directs.

## D80 — The market maker is inventory-neutral, using shorting for asks, with a fee-clearance check as a standing invariant

- **Status:** Decided · **Date:** 2026-07-03 · **Phase:** 12
- **Context / problem:** With the underwriter role removed (D79), the MM should
  revert to its originally-intended target-zero design. Being seeded structurally
  long made its P&L a directional bet -- it marked losses whenever a club it was
  forced to hold fell. Separately, the Phase 11 transaction fee was never checked
  against its spread: a spread that does not clear twice the per-side fee loses
  money on every round trip no matter how well timed.
- **Decision:** An inventory_neutral MM mode: target_position is zero for every
  symbol at all times, no opening seed, and asks are supported by shorting
  (bounded by margin) rather than inventory ownership -- exactly the relaxation
  Phase 10's shorting enabled. max_position is re-scoped to a tight symmetric
  band. A clears_fee() check (round-trip spread capture > round-trip fee ×
  safety_margin) is a pure predicate run before any full-season P&L is trusted.
  Off by struct default (seeded mode preserved for existing tests); the config
  file opts in.
- **Alternatives considered:** Keeping the glide-to-zero seed with a smaller
  seed_qty (rejected -- still a directional book, just smaller); an
  inventory-based fee schedule (rejected per plan §1.3 -- a flat fee with a
  re-tuned spread is enough to test the hypothesis).
- **Implementation:** `market_maker.{hpp,cpp}` (inventory_neutral,
  fee_safety_margin, clears_fee, glide_target/initial_inventory guards, the fees
  accumulator + fee-drag report line), `config/market_maker.json`.
- **Metrics / result:** A/B on one seed isolates the two fixes: inventory
  neutrality drops |directional exposure| (seeded −0.73 → neutral ~−0.35 to
  −0.68 depending on float) and turns the season spread capture positive
  (+11k at the tuned config vs a loss when seeded); the fee-clearance check is
  what guarantees the spread is wide enough to matter. `test_market_maker_
  season.cpp` MM08 covers the fee path; `asan`/`tsan`-clean.
- **Deviates from plan:** No.

## D81 — Float is sized against aggregate deployable capital; four calibration metrics measure the phase

- **Status:** Decided · **Date:** 2026-07-03 · **Phase:** 12
- **Context / problem:** Even with the wall gone, oversized float relative to
  deployable capital leaves price insensitive to demand -- there is always more
  supply at each level than conviction can absorb. And the phase needs metrics
  to attribute each fix rather than eyeball a screenshot.
- **Decision:** A second, binding constraint on the share-count formula:
  total_market_cap and recommend_share_divisor size share_divisor so opening
  market cap is on the order of (bot_count × starting_cash × equity_allocation),
  applied to the whole config up front so the harness's shadow books and the
  real Application agree on the count. Four metrics: float utilization and price
  stickiness (recording projections), the MM's explicit fee-drag line, and MM
  directional exposure (correlation of the MM's INVENTORY value -- not net
  worth, which dividends swamp -- with a market index). All off/defaulted so
  pre-Phase-12 seasons are unchanged.
- **Implementation:** `listing_book.{hpp,cpp}`, `season_metrics.{hpp,cpp}`,
  `market_maker.{hpp,cpp}` (directional_exposure/fees_paid), `season_simulator.
  {hpp,cpp}` (float sizing transform, exposure sampling), `season_sim_main.cpp`
  (--float-multiple, richer --metrics).
- **Metrics / result:** `test_season_metrics.cpp` (float utilization, price
  stickiness); A/B confirms the plan's theory -- lowering float (multiple 1.0 →
  0.4) drops price stickiness (0.33 → 0.26), evidence price can now sustain
  genuine moves. Float sizing is a live calibration parameter, not a one-time
  constant (revisit whenever capital assumptions change).
- **Deviates from plan:** No.

## D82 — The human trades as an orchestrator-mediated lock-step participant, never a direct gateway socket

- **Status:** Decided
- **Date:** 2026-07-05
- **Context / problem:** Phase 13 puts a human in the same market as the
  lock-step bot fleet. The lock-step protocol (D57) requires every socket read
  to be an exact count predicted by `ShadowBook::preview`; a resting order the
  shadow books don't know about breaks every bot's and the MM's fill
  accounting, and with it the differential-test property of the whole harness.
- **Decision:** The human is the third special participant shape, exactly like
  the market maker (D63): a real authenticated gateway session owned by the
  orchestrator thread, a new shadow owner tag range (`kFirstHumanOwner = -4`,
  human k = -4-k), maker-frame draining (`read_human_maker_fill`), and one
  complete lock-step action per command. The browser talks to an HTTP layer
  that forwards actions to the orchestrator via a command queue — it never
  opens its own order-entry WebSocket.
- **Alternatives considered:** Direct browser→gateway WS (the Phase 4 path):
  rejected — human resting orders would be invisible to the shadow books, so
  every bot marketable order crossing one would fail the exact-count read and
  abort the season. Relaxing the exact-count reads to tolerate unknown fills:
  rejected — that discards the shadow-book oracle, i.e. the continuous
  verification that makes a season a differential test.
- **Implementation:** `season_simulator.{hpp,cpp}`: `HumanParticipant`,
  `human_join/human_submit/human_cancel`, human branches at the three
  `maker_owner` dispatch sites, humans in the dividend oracle and
  `capture_ledger_truth`; `shadow_book.hpp` owner-tag helpers. A human's
  invalid/unaffordable order returns a reason to the UI instead of throwing
  (bots' unexpected-reject-is-fatal rule stands for bots).
- **Consequences:** The human gets the same validation/reservation/attribution
  path as every client (D57 upheld) and every human trade is still verified
  against the shadow book and recorded at verified observation points (D59).
  The human cannot trade *between* orchestrator commands — acceptable at human
  timescales.
- **Metrics / result:** `test_gameweek_controller.cpp` +
  `test_play_mode.cpp`; full prior suite (incl. byte-for-byte reproducibility
  capstone) green — 396/396 debug.
- **Deviates from plan:** No — realizes plan §3.2 under the D57 constraint.

## D83 — run() decomposed into paced steps; GameweekController owns the human-driven season clock

- **Status:** Decided
- **Date:** 2026-07-05
- **Context / problem:** Phase 7's `SeasonSimulator::run()` owns the clock and
  plays a season to completion; Phase 13 needs the season to pause and wait
  for a person between gameweeks (plan §1.1: "invert who owns the clock").
- **Decision:** `run()` is refactored into public paced steps with unchanged
  statement order — `start() / open_window(gw) / window_round(gw) /
  resolve_gameweek(gw) / finish()` — and `run()` becomes a loop over exactly
  those calls, so headless and human-paced seasons are one code path. A new
  `GameweekController` (sim_play) runs the steps on its own orchestrator
  thread: `PRE_SEASON → TRADING_WINDOW ⇄ RESOLVING → SEASON_COMPLETE`, where
  the ONLY exit from a trading window is an explicit human `advance()`.
  During a window, bots run one full lock-step round per wall-clock
  `cadence_ms` tick (default 2 s); the sim clock sits fixed one day before
  kickoff and only moves during resolve. Cross-thread commands (join / order /
  cancel / advance / state) arrive through a mutex+condvar queue of
  packaged tasks; the queue is a mandatory tsan gate.
- **Alternatives considered:** A UI bolted onto the autonomous loop (pause
  flags inside run()): rejected — pacing logic tangled into the harness, and
  no place for the human command seam. Advancing the sim clock during windows:
  rejected — window length is human-controlled, so any clock mapping would be
  arbitrary; a fixed pre-kickoff instant keeps `seconds_to_kickoff`
  observations honest and resolve semantics identical to run().
- **Implementation:** `season_simulator.{hpp,cpp}` (step extraction),
  `gameweek_controller.{hpp,cpp}`, `play_service.{hpp,cpp}` (PlayApi adapter);
  `sim_play` CMake target; `season_play` executable.
- **Consequences:** RESOLVING runs as one batch inside the advance command, so
  orders posted mid-resolve are rejected (`market_closed`) rather than queued
  into the next window. A season-fatal harness exception surfaces as phase
  `Failed` with the message, never a hang.
- **Metrics / result:** pacing + resolve-chain tests in
  `test_gameweek_controller.cpp`; reproducibility capstone unchanged.
- **Deviates from plan:** No — this is plan §2.3/§3.3.

## D84 — The £2,000 onboarding grant is an in-process explicit-amount signup; the wire protocol cannot express an amount

- **Status:** Decided
- **Date:** 2026-07-05
- **Context / problem:** The human's fixed £2,000 grant (plan §2.2) must not
  become a wire-level "signup with amount" message — any client could mint
  cash.
- **Decision:** `AccountRegistry::signup(name, Cents)` overload, callable only
  from the trusted application layer (same trust position as
  `broker_cash_schedule`), which neither reads nor consumes a schedule slot.
  `SeasonSimulator::human_join` creates the account in-process, then the
  human's gateway session `authenticate`s with the returned token — the same
  credential path as any reconnecting broker. Grant constant lives in
  `GameweekControllerConfig::human_starting_cash` (= 200'000 cents),
  overridable via `season_play --human-cash`.
- **Alternatives considered:** Optional amount on the WS `signup` message:
  rejected outright (money-minting hole). A one-slot schedule entry: rejected
  — humans register at arbitrary times, which would shift scheduled bots'
  draws (D78's seeded cash distribution must stay stable).
- **Implementation:** `account_registry.{hpp,cpp}` (`create_account` helper),
  `season_simulator.cpp` (`human_join`).
- **Consequences:** Fixed, fair, predictable onboarding, distinct from the
  bots' distribution draws; no new attack surface on the gateway.
- **Metrics / result:** grant amount asserted end-to-end over HTTP against the
  real ledger in `test_play_mode.cpp`.
- **Deviates from plan:** No.

## D85 — Bare-minimum self-hosted auth: Argon2id hashes + in-memory sessions, in a pure auth_core library

- **Status:** Decided
- **Date:** 2026-07-05
- **Context / problem:** Phase 13 needs register/login for the web app with
  the fewest possible dependencies — no email, OAuth, reset flows, or MFA
  (plan §1.2/§3.4) — but password handling must still be done correctly.
- **Decision:** New `auth_core` library (no Asio/Boost/custody — joins
  unit_tests): `AuthService` stores usernames → Argon2id encoded hashes
  (reference implementation, FetchContent-pinned tag 20190702 — the phase's
  single new dependency) and issues random 128-bit hex session tokens kept in
  an in-memory map. Login failure is indistinguishable for unknown-user vs
  wrong-password. Registration is two-phase in `PlayService` (claim username →
  mint exchange account → bind), rolled back if account creation fails.
  Auth state is deliberately volatile: credentials are the one thing NOT
  reconstructable from the Phase 8 event log; a flat file is the future
  persistence path (plan §2.6).
- **Alternatives considered:** libsodium: heavier system dependency for one
  function. FNV-1a like the broker tokens: fine for random 128-bit tokens,
  never acceptable for low-entropy human passwords. bcrypt single-header
  ports: less canonical than the PHC reference Argon2.
- **Implementation:** `include/exchange/auth/auth_service.hpp`,
  `src/auth/auth_service.cpp`, argon2 FetchContent + `argon2_ref` static
  target in the root CMakeLists (C language enabled for it alone).
- **Consequences:** Interactive-grade cost parameters (t=2, m=32MiB) are a
  local-play tradeoff, recorded in-code to raise before any public exposure;
  encoded hashes carry their parameters so raising them later is
  non-breaking.
- **Metrics / result:** `tests/auth/test_auth_service.cpp` (hash-not-plaintext,
  login accept/reject, uniqueness, session binding).
- **Deviates from plan:** No.

## D86 — HTTP serving is a fifth, PlayApi-only Beast stack; the browser polls state but streams market data

- **Status:** Decided
- **Date:** 2026-07-05
- **Context / problem:** The plan (§2.1/§3.1) makes the exchange process the
  entire backend: static files + a JSON API from the existing C++ process, no
  web framework, no separate tier.
- **Decision:** `server_web` is a fifth deliberately separate Beast stack
  (D27 extended; concrete executors per D31, acceptor close on its own strand
  per D33), never composed into `ExchangeServer`. It is pure transport: its
  only collaborator is the abstract `PlayApi` interface — no router, sink,
  ledger, or sim dependency — implemented by `PlayService` (sim_play), the
  same dependency-inversion shape as `BrokerageContext` (D36). Routes:
  sanitized static files from `web/` plus
  `/api/{register,login,state,order,cancel,advance}` with bearer-token auth.
  The UI polls `/api/state` (~1 Hz) for portfolio/phase — an explicit,
  recorded v1 choice for a local single-user product — while the live book and
  tape stay push-driven over the existing public market-data WebSocket
  (D38 intact: the page computes no money and sends nothing on that socket).
- **Alternatives considered:** Reusing an existing WS stack for HTTP: rejected
  — every existing acceptor upgrades straight to WebSocket, and mixing roles
  is what D27 exists to prevent. A push WebSocket for portfolio/phase: cleaner
  but more surface; deferred until polling actually hurts (it cannot violate
  correctness — the ledger is the single source the poll reads).
- **Implementation:** `include/exchange/server/web/{play_api,http_server}.hpp`,
  `src/server/web/http_server.cpp`, `web/play.{html,js,css}`,
  `season_play_main.cpp` (wiring + `--http-port/--web-root/--cadence-ms`).
- **Consequences:** API handlers may block an io thread briefly on the
  orchestrator (bounded by the command's own semantics); io_thread_count=2
  keeps static serving responsive through a resolve. HTTPS/rate
  limiting/CSRF remain explicitly pre-public-launch work (plan §1.4).
- **Metrics / result:** `test_play_mode.cpp` drives the full HTTP surface
  (auth gates, static serving incl. traversal rejection, order flow into the
  real router, human-owned pacing, a complete mini season) — also the
  phase's tsan gate for the new stack.
- **Deviates from plan:** No.
