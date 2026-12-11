# Phase 2 Build Plan — Concurrency & Networking (Order Entry Service)

**Scope:** Turn the Phase 1 `MatchingEngine` library into a running service — one engine instance per symbol, each on its own thread, reachable over the network via a defined order-entry protocol. By the end of this phase, an external process (a script, a bot, or eventually your UI) can connect over TCP/WebSocket, submit orders, and receive fills — for real, across a network boundary, not just in-process function calls.

**Definition of done:** You can run the service as a standalone process, connect to it from a *separate* client process, submit orders for multiple symbols concurrently, and get correct fills back — with no data races, no deadlocks, and no order lost or duplicated under concurrent load.

**Dependency:** This phase assumes Phase 1's `MatchingEngine` is complete, tested, and its public interface (`submit_order` / `cancel_order` / `get_book_snapshot`) is stable. If you're still changing that interface, finish Phase 1 first — Phase 2 wraps that interface, it doesn't renegotiate it.

---

## 1. Research Phase

### 1.1 Concurrency concepts to understand
- **Why exchanges shard by symbol, not lock a shared book.** A single matching engine instance is inherently sequential (price-time priority requires a strict order of operations) — so the standard real-world solution isn't "make the book thread-safe," it's "give every symbol its own single-threaded engine, and route orders to the right one." This avoids lock contention on the hot path entirely. Internalize this before designing anything — it's the single biggest architectural decision of this phase.
- **Single Producer, Single/Multi Consumer queues.** You need a queue per symbol that many network connections can write into (orders arriving from different clients) but only one thread (that symbol's engine thread) reads from. This is an MPSC (multi-producer, single-consumer) pattern.
- **Mutex vs. lock-free queues** — know what each is, and know that you should start with a mutex-protected `std::queue` and *only* move to a lock-free structure (e.g. `boost::lockfree::queue`, or a hand-rolled ring buffer) once you've measured contention as an actual bottleneck. Premature lock-free code is a classic way to introduce subtle bugs for no measured benefit.
- **`std::thread`, `std::mutex`, `std::condition_variable`** basics — enough to build a blocking producer/consumer queue correctly, including spurious wakeup handling on the condition variable.
- **Thread lifecycle and shutdown.** How do you cleanly stop N engine threads without losing in-flight orders or hanging? Research graceful shutdown patterns (poison-pill messages on the queue is the simplest one) before you need it.

### 1.2 Networking concepts to understand
- **Boost.Asio fundamentals** — the `io_context`, async operations (`async_read`, `async_write`), and the callback/coroutine model. Asio is asynchronous by default, which is a different mental model than blocking socket code — budget real time to get comfortable with this before writing the server.
- **TCP vs. WebSocket** — for this phase, plain TCP with a line-delimited or length-prefixed JSON protocol is enough. WebSocket adds browser-compatibility (useful once Phase 4's UI exists) but also adds a handshake/framing layer you don't strictly need yet. Decide now (see Section 3) rather than building both.
- **Message framing** — how does a reader know where one message ends and the next begins on a TCP stream (which has no built-in message boundaries)? Options: newline-delimited JSON, or a length-prefix header before each message. Understand both before picking one.
- **Backpressure** — what happens if a client sends orders faster than the engine can process them? You don't need a sophisticated answer yet, but you should understand the question exists before it surprises you.

### 1.3 Explicitly out of scope for this research pass
Don't research market data fan-out/pub-sub (that's Phase 3), FIX/ITCH binary protocols (a later refinement, not needed for a working v1), or performance tuning of the network layer (Phase 5). Get a *correct*, simple concurrent networked service first.

---

## 2. Design Phase

### 2.1 Process architecture

```
                    ┌─────────────────────────────────┐
                    │         ExchangeServer            │
                    │                                    │
  TCP clients ──────┼──▶ Connection Handler (per client) │
                    │        │                            │
                    │        ▼                            │
                    │   Order Router (symbol → queue)      │
                    │        │                            │
                    │        ▼                            │
                    │  ┌──────────┐  ┌──────────┐         │
                    │  │ Symbol A │  │ Symbol B │  ...     │
                    │  │  queue   │  │  queue   │          │
                    │  └────┬─────┘  └────┬─────┘         │
                    │       ▼             ▼                │
                    │  Engine Thread A  Engine Thread B     │
                    │  (MatchingEngine) (MatchingEngine)    │
                    └─────────────────────────────────┘
```

Key point: connection handling (I/O-bound, many concurrent clients) and matching (CPU-bound, one thread per symbol) are deliberately different concurrency domains. Don't let network connection threads touch a `MatchingEngine` directly — everything goes through that symbol's queue.

### 2.2 The per-symbol engine actor

Each symbol gets:
- One `MatchingEngine` instance (from Phase 1, unmodified)
- One dedicated `std::thread` running a loop: pop from queue → call `engine.submit_order()` → push resulting fills to an outbound channel
- One inbound queue (MPSC: any connection thread can push, only this engine thread pops)

```cpp
class SymbolEngineActor {
public:
    void submit(Order order);      // thread-safe; called by any connection handler
    void request_shutdown();       // pushes a poison-pill, joins the thread
private:
    void run();                     // the loop, owns the MatchingEngine exclusively
    MatchingEngine engine_;
    ThreadSafeQueue<Order> inbox_;
    std::thread worker_;
    OutboundSink& fills_out_;       // where fills get published — see 2.4
};
```

This is the single most important class in Phase 2 — it's the boundary that turns your Phase 1 library into a safe concurrent service. Get its thread-safety right in isolation (unit test it with multiple producer threads hammering `submit()`) before wiring up real networking on top.

### 2.3 The order router

A simple map from symbol string → `SymbolEngineActor*`, built once at startup from your symbol registry (the 16 stocks from your earlier listing question). Connection handlers look up the right actor and call `.submit()` — they never touch a `MatchingEngine` or a queue directly.

```cpp
class OrderRouter {
public:
    void route(Order order);  // looks up order.symbol, forwards to that actor
private:
    std::unordered_map<std::string, std::unique_ptr<SymbolEngineActor>> actors_;
};
```

### 2.4 Wire protocol

**Decision needed now:** message format and framing. Recommendation for v1 — newline-delimited JSON over plain TCP:

```
{"type":"new_order","symbol":"ACME","side":"buy","price":10025,"qty":100,"order_type":"limit"}\n
{"type":"cancel","symbol":"ACME","order_id":4821}\n
```

Server responses, also newline-delimited JSON, back on the same connection:

```
{"type":"ack","order_id":4821}
{"type":"fill","order_id":4821,"counterparty_id":4790,"price":10025,"qty":50}
{"type":"reject","reason":"invalid_price"}
```

Why JSON + newlines and not a binary protocol yet: it's human-readable (you can `telnet`/`nc` into your own exchange and debug by hand), trivial to frame (read until `\n`), and trivial to parse (any JSON library). This is a deliberate simplicity-over-performance choice for Phase 2 — revisit it in Phase 5 if/when you've measured that serialization is actually a bottleneck.

**Note prices arrive as integers** (10025 = $100.25 at 1-cent tick size) — this is your Phase 1 decision (3.1 in the previous plan) propagating correctly into the wire format. Don't let floats leak in at this boundary either.

### 2.5 Connection handling model

With Boost.Asio, each client connection is handled asynchronously on a shared `io_context` — you do **not** need one OS thread per connection. A small pool of threads (e.g. `std::thread::hardware_concurrency()`) running `io_context.run()` can handle many concurrent connections via async I/O. This is a different concurrency domain from the per-symbol engine threads in 2.2, and that separation is intentional — I/O concurrency and matching concurrency have different characteristics and shouldn't be forced onto the same threading model.

### 2.6 Test plan (design before implementing)

- `SymbolEngineActor` unit test: multiple threads call `submit()` concurrently on the same actor; verify no orders are lost, no crash, no corrupted book state (compare against single-threaded Phase 1 test expectations)
- Graceful shutdown: submit orders, request shutdown mid-stream, verify no order is silently dropped and the thread joins cleanly
- Protocol round-trip: a test client sends a raw JSON message, verify the server parses it into the correct `Order` and returns a correctly-formed ack/fill/reject
- Malformed input: garbage JSON, missing fields, wrong types — verify the server rejects cleanly with an error message, does not crash, does not hang the connection
- Multi-client, multi-symbol integration test: two or more test clients connected simultaneously, submitting to different symbols, verify each symbol's fills are correct and isolated from the other symbol's activity
- Load smoke test: one client blasting hundreds/thousands of orders rapidly at one symbol — verify correctness holds (not performance yet — that's Phase 5) under queue backpressure

---

## 3. System-Defining Decisions

### 3.1 Sharding boundary: symbol-per-thread, no exceptions

Every order, regardless of which client or connection it came from, is routed to exactly one `SymbolEngineActor` based on its symbol, and that actor is the *only* thing that ever touches its `MatchingEngine`. Do not add any code path that lets a connection handler bypass the queue "just this once" (e.g. for a synchronous snapshot read) — this is the guarantee that makes the whole system correct, and one exception silently reintroduces the race conditions Phase 1's single-threaded design was meant to avoid.

### 3.2 TCP + JSON, not WebSocket + binary, for v1

Decided in 2.4. This is reversible later (Phase 4 can add a WebSocket adapter that translates to/from your internal order representation) so it's a safe simplification now, not a corner you're painting yourself into.

### 3.3 Queue backpressure policy

Decide now what happens when a symbol's inbound queue grows unbounded faster than its engine thread can drain it (a slow engine thread, or a client sending unrealistically fast). **Recommendation for v1: unbounded queue, but log a warning past a threshold size.** A hard cap that rejects orders is more "correct" for a real system but adds failure-mode complexity you don't need yet; note it in Section 4 as a forward-compatibility concern instead.

### 3.4 One `OrderId` sequence — global or per-symbol?

Phase 1 assumed a single engine assigning sequential IDs. Now you have multiple engines (one per symbol) running concurrently — decide: does each `SymbolEngineActor` own its own independent ID sequence (simpler, no cross-thread coordination), or is there one global atomic counter shared across all symbols (globally unique IDs, useful later for a unified audit log)? **Recommendation: global atomic counter** (`std::atomic<uint64_t>`), incremented via `fetch_add` at the router level before an order is dispatched to its actor. This costs one atomic increment per order (cheap, lock-free) and saves you from ever having to disambiguate "order 4821 on symbol A" from "order 4821 on symbol B" later — a real headache once you build a unified fill/audit stream in Phase 3+.

### 3.5 Fills delivery: synchronous response vs. async push

Decide whether a client that submits an order gets its resulting fills back as a direct response on the same request, or whether all fills (including ones from *other* clients' orders crossing yours) get pushed asynchronously as a stream the client subscribes to. **Recommendation: async push stream, even for your own order's fills.** This matches how real exchanges behave (your order can keep getting filled by other people's activity after your initial submission returns), and building this pattern now means Phase 3's market data fan-out is a natural extension of a pattern you already have, not a new one.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **Reuse Phase 1's `MatchingEngine` unmodified.** If you find yourself wanting to change its interface to accommodate networking, stop — that's a sign the Phase 1/Phase 2 boundary (3.4 in the Phase 1 plan) wasn't clean enough, and the fix is a thin adapter in Phase 2, not surgery on Phase 1.
- **No market data fan-out to third parties yet.** A client can see fills on *its own* orders; broadcasting book/trade updates to all subscribers is Phase 3. Keep this phase scoped to order entry.
- **No persistence.** If the process restarts, all books and orders are gone. That's fine for now — durability is a real design problem (write-ahead logs, recovery) that deserves its own focused pass later, not a bolt-on here.

### 4.2 Soft constraints worth respecting anyway
- Keep connection-handling code (I/O) and matching code (CPU) in clearly separate modules/files, even though they run in the same process — this mirrors the two different concurrency domains (2.5) and will make it much easier to reason about where a bug lives.
- Log every order's full lifecycle (received → routed → acked/rejected → filled) with its global order ID, even to stdout for now — this is cheap to add now and will save you significant debugging time once you have concurrent threads and network timing involved, where "just add a print statement" becomes much harder after the fact.

### 4.3 Forward-compatibility constraints
- The `Fill` push mechanism (3.5) should be structured so that "push to the client who submitted this order" and "push to every subscriber of this symbol's market data" are the same underlying mechanism with a different subscriber list — this is what makes Phase 3 additive rather than a rewrite.
- Don't hardcode "16 symbols" anywhere in the router/actor management code — read the symbol list from your registry/config at startup, so adding or removing listed stocks later is a config change, not a code change.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions (on top of Phase 1)
- **Boost.Asio** (header-only if you use standalone Asio, or via full Boost) — this is your first real external dependency; use CMake's `find_package` or `FetchContent` to bring it in cleanly rather than manually managing headers.
- **A JSON library** — `nlohmann/json` is the standard, ergonomic choice for C++ and pairs well with the newline-delimited protocol in 2.4.
- Your CMake setup from Phase 1 needs to grow to link these in; this is a good moment to also split your build into a `core` library (Phase 1 engine, no dependencies) and a `server` executable (depends on Asio + JSON) — keeping the dependency-free core clean is worth the small extra CMake effort.

### 5.2 Expected resource footprint
- **Threads:** one per symbol (16, for your listing) + a small Asio thread pool for I/O (typically `hardware_concurrency()`, so 4–16 depending on your machine) + the main thread. Comfortably within what a laptop handles without tuning.
- **Memory:** each `SymbolEngineActor` carries its `MatchingEngine` (Phase 1 footprint, single-digit MB at most) plus a queue buffer — total memory for 16 symbols is still trivial, low tens of MB at most under normal test load.
- **Latency:** at this phase, don't chase numbers — get it *working*, and treat "orders round-trip correctly over the network within, say, low tens of milliseconds on localhost" as a sanity check that nothing is pathologically wrong (e.g. an accidental `sleep`, or Nagle's algorithm batching small TCP writes — worth knowing `TCP_NODELAY` exists, but don't rabbit-hole on it yet). Real latency optimization is Phase 5, with actual measurement tooling, not guesswork here.
- **Connections:** a personal project realistically has single-digit to low-double-digit concurrent clients (you, a few bots, test scripts) — nowhere near a scale where Asio's async model is even slightly strained.

### 5.3 Effort/time budget
- Research (Section 1): a day or two — Asio's async model in particular has a real learning curve if you haven't done async C++ before; don't rush this
- Design (Section 2): half a day to a day, and it's worth diagramming the actor/queue/thread relationships (2.1) on paper before coding — this is the phase where a design mistake is most expensive to unwind later
- Implementation: expect this to be the largest phase so far in wall-clock time, not because the matching logic changed (it didn't — you're reusing Phase 1), but because getting a correct, deadlock-free, cleanly-shutting-down concurrent networked service right, with a real test suite around it, is genuinely more work than the algorithmic core was
- Budget real time specifically for the shutdown/cleanup path (2.6) — it's the part most likely to be skipped under "it works, ship it" pressure, and the part most likely to bite you with a hung process or leaked thread later

---

## 6. Success Criteria for Phase 2

You're done — and ready to move to Phase 3 — when:
1. The exchange runs as a standalone process, and you can connect to it from a genuinely separate client process (not in-process function calls) and trade successfully
2. Multiple clients can submit orders to different symbols concurrently with no data races — verified by your concurrent `SymbolEngineActor` test (2.6), not just "it seemed fine when I tried it"
3. A malformed or malicious-looking message from a client cannot crash the server or corrupt another client's session
4. You can shut the server down cleanly (no hung threads, no lost in-flight orders) and restart it
5. You can explain why connection-handling concurrency (Asio, I/O-bound) and matching concurrency (one thread per symbol, CPU-bound) are deliberately separate concerns in your design — and why collapsing them into one model would have been a mistake
6. The `Fill` delivery mechanism (3.5) is structured generally enough that "broadcast to everyone" in Phase 3 is an extension, not a rewrite
