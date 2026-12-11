# Phase 3 Build Plan — Market Data Distribution

**Scope:** Take every trade and book change happening inside your Phase 2 service and broadcast it, fairly and consistently, to any number of subscribers — not just the client whose order caused the event. By the end of this phase, a client can connect, subscribe to a symbol, and receive a live, gap-detectable stream of trades and book updates, independent of whether it's trading itself.

**Definition of done:** You can run two or more subscriber clients against the running exchange, have a third client actively trading, and watch both subscribers receive an identical, correctly-sequenced, gap-free stream of market data for the symbols they're subscribed to — including a correct starting snapshot if they connect mid-session.

**Dependency:** This phase assumes Phase 2's `SymbolEngineActor` and its `Fill` push mechanism (designed in Phase 2, Section 3.5, specifically to generalize into this) are working. If fills are still only reaching the client that submitted the order, that generalization needs finishing first — this phase extends that pattern to "push to every subscriber," it doesn't invent a new delivery mechanism from scratch.

---

## 1. Research Phase

### 1.1 Domain concepts to understand
- **What market data actually consists of**, as distinct categories, because they have different update frequencies and different fairness requirements:
  - **Trades** — every executed fill, immutable once published (price, qty, timestamp)
  - **Top of book** — best bid/ask price and size, changes frequently
  - **Full depth / order book updates** — every price level, every add/remove/modify; highest frequency, most data
  - You don't need all three in v1, but decide which you're building (see Section 3.1) with your eyes open about the tradeoff.
- **Snapshot + incremental updates**, the standard pattern real feeds use: a subscriber connecting mid-session first receives a full snapshot of current state, then a stream of incremental changes from that point forward. Without this, a client that connects after trading has already started has no idea what the current book looks like — it would only see *changes* to a state it never received.
- **Sequence numbers and gap detection.** Every message on a feed carries a monotonically increasing sequence number (per symbol, typically). Clients track the last sequence number they've seen; if they receive `1005` after `1003`, they know they missed `1004` and can request a fresh snapshot rather than silently operating on stale/incomplete state. This is what "fair and reliable" actually means in market data — not just "broadcast it," but "let subscribers detect when they've lost something."
- **Fan-out fairness.** In a real exchange, no subscriber should get a materially privileged view (e.g. seeing a trade before another subscriber due to arbitrary connection handling order). For your personal-project scale this is more a conceptual lesson than a hard engineering problem, but design the broadcast loop (Section 2) so you're not accidentally giving connection #1 a systematic head start over connection #50.

### 1.2 Technical concepts to understand
- **Publish/subscribe patterns in C++** — at minimum, understand the "observer with a subscriber list per topic" pattern well enough to implement it yourself; you don't need an external message broker (Kafka, Redis pub/sub) for this scale, and pulling one in would add operational complexity disproportionate to what a personal project needs.
- **WebSocket protocol basics**, if you're moving off plain TCP for this phase (see 3.2) — the handshake (HTTP Upgrade), framing, and ping/pong keepalive. `Boost.Beast` (built on top of Asio, which you already have from Phase 2) is the natural choice here since it shares the same `io_context` model you're already using.
- **Slow consumer handling.** What happens when one subscriber's connection can't keep up with the broadcast rate (a slow network, a stalled client)? Research the standard options — drop the slow subscriber, buffer with a cap and disconnect on overflow, or apply backpressure to the whole feed (almost never the right answer for market data, since it would slow down fast subscribers for one slow one). You want to understand this before it happens to you, not while debugging it live.

### 1.3 Explicitly out of scope for this research pass
Don't research FIX/ITCH binary encoding, multicast UDP, or hardware timestamping — those are real-exchange-scale concerns. Don't research message brokers (Kafka/RabbitMQ) — unnecessary operational weight for this scale, and the in-process pub/sub pattern in 1.2 is a better learning exercise anyway, since you'll understand every part of it.

---

## 2. Design Phase

### 2.1 What each `SymbolEngineActor` publishes

Extend the Phase 2 actor (which already emits `Fill` events) to also emit **book update events** whenever the book changes shape — a new order rests, a resting order is fully or partially consumed, or a cancel removes one. Both event types flow out of the same place: right after `MatchingEngine::submit_order()` / `cancel_order()` returns, inside the actor's run loop.

```cpp
enum class MarketEventType { Trade, BookUpdate };

struct MarketEvent {
    MarketEventType type;
    std::string     symbol;
    uint64_t        sequence;      // per-symbol, monotonic — see 3.3
    Timestamp       ts;
    // Trade fields
    Price trade_price; Qty trade_qty;
    // BookUpdate fields
    Side side; Price level_price; Qty new_level_qty;  // 0 = level removed
};
```

Keep `Trade` and `BookUpdate` as one variant/struct family rather than two entirely separate pub/sub systems — subscribers will generally want both, sequenced together, and splitting them into unrelated streams reintroduces exactly the kind of "which one happened first" ambiguity sequence numbers exist to solve.

### 2.2 The publisher / topic registry

```cpp
class MarketDataPublisher {
public:
    void publish(const MarketEvent& event);          // called by the SymbolEngineActor
    SubscriptionHandle subscribe(const std::string& symbol, Subscriber& sub);
    void unsubscribe(SubscriptionHandle handle);
private:
    std::unordered_map<std::string, std::vector<Subscriber*>> subscribers_by_symbol_;
    std::mutex subscribers_mutex_;   // protects the subscriber list, not the hot matching path
};
```

Critical design point: `publish()` is called from the symbol's engine thread (Section 2.2 of the Phase 2 plan), so it must be fast and must **never block on a slow network write**. The publisher's job is to hand the event off (e.g. push into each subscriber's outbound queue) and return immediately — the actual network write happens asynchronously on the connection's own I/O, not synchronously inside the matching thread. Violating this is the single easiest way to let one slow subscriber degrade your entire exchange's matching latency — worth internalizing as a hard rule, not a suggestion.

### 2.3 Subscriber connection handling

Each subscriber connection (WebSocket, per 3.2) owns an outbound queue that `MarketDataPublisher::publish()` pushes into, and a dedicated async write loop (via Boost.Beast/Asio) that drains it. This mirrors the actor/queue pattern from Phase 2 — same shape, different direction (fan-out instead of fan-in):

```
SymbolEngineActor ──publish()──▶ MarketDataPublisher ──push──▶ per-subscriber outbound queue ──▶ async write to socket
```

### 2.4 Snapshot on subscribe

When a client subscribes to a symbol, before any incremental updates are sent, send one snapshot message built from `MatchingEngine::get_book_snapshot()` (already part of your Phase 1 interface) — top N price levels per side, plus the current sequence number at the moment the snapshot was taken. From that point forward, the client applies incremental updates whose sequence number is exactly one greater than the last one it processed.

```json
{"type":"snapshot","symbol":"ACME","sequence":10452,"bids":[[10025,300],[10024,150]],"asks":[[10026,200]]}
{"type":"trade","symbol":"ACME","sequence":10453,"price":10026,"qty":50}
{"type":"book_update","symbol":"ACME","sequence":10454,"side":"ask","price":10026,"qty":150}
```

There's a real subtlety here: the snapshot must be taken *and* the subscriber added to the live broadcast list as a single atomic step from the engine thread's perspective, or you risk a race where an update happens between "read the snapshot" and "start receiving live updates," silently dropping an event. The cleanest way to handle this: the subscribe request itself goes through the symbol's inbound queue (same as an order does) so the engine thread processes it in sequence — it generates the snapshot and flips the subscriber into the live list in one uninterrupted step on that thread, with no other thread able to interleave a change in between.

### 2.5 Test plan (design before implementing)

- Single subscriber, single symbol: subscribe, then trigger trades from another test client, verify every trade and book update arrives, in order, with contiguous sequence numbers
- Two simultaneous subscribers to the same symbol: verify both receive an identical sequence of events (not just "eventually consistent," but the same events in the same order)
- Late subscriber: start trading first, *then* subscribe — verify the snapshot reflects current state accurately and the first incremental update's sequence number is exactly snapshot-sequence + 1
- Multi-symbol: subscriber subscribed only to symbol A receives nothing when symbol B trades
- Slow/stalled subscriber: simulate a subscriber that stops reading — verify it doesn't block or slow down publishing to other subscribers, and gets disconnected (or its queue caps and drops) per your policy in 3.4, rather than growing memory unboundedly
- Sequence gap detection (client-side logic, but worth testing): feed a test client a deliberately corrupted stream missing a sequence number, verify it detects the gap rather than silently continuing

---

## 3. System-Defining Decisions

### 3.1 Scope of data published: trades + top-of-book/depth updates, not full order-by-order detail

Real exchanges often publish full order-by-order add/modify/cancel detail (this is what feeds like ITCH provide). For this phase, **recommendation: publish trades plus price-level updates (2.1's `BookUpdate`, which is level-aggregated: "this price level now has this much total quantity"), not individual order-level detail.** This is materially simpler to implement and test, still teaches the core snapshot+incremental+sequencing pattern fully, and is genuinely what most consumers of market data (charts, simple trading bots) actually want. Full order-by-order detail is a reasonable stretch goal once this is solid, not a v1 requirement.

### 3.2 Move to WebSocket now, via Boost.Beast

Phase 2 deliberately deferred WebSocket in favor of plain TCP+JSON for order entry (simplicity). For market data specifically, **recommendation: use WebSocket now.** Two reasons this phase is the right place to introduce it: first, market data is inherently a long-lived, server-push stream — exactly what WebSocket is designed for, more naturally than raw TCP framing. Second, it sets you up for Phase 4's browser-based UI, which can only speak WebSocket (or HTTP polling, which is a worse fit for live data) — so you're not doing this conversion twice. Order entry (Phase 2) can stay on TCP+JSON for now; there's no requirement that both use the same transport, and keeping them decoupled is fine.

### 3.3 Sequence numbers: per-symbol, not global

Each symbol's `SymbolEngineActor` owns its own monotonic sequence counter for `MarketEvent`s, independent of other symbols and independent of the global `OrderId` counter from Phase 2. **Rationale:** a subscriber to one symbol shouldn't see gaps in its sequence just because *other* symbols were busy trading — per-symbol sequencing keeps gap detection meaningful and simple (2.5's test case) rather than requiring subscribers to understand a shared-but-sparse global sequence.

### 3.4 Slow subscriber policy: bounded queue, drop-and-disconnect on overflow

**Decision:** each subscriber's outbound queue (2.3) has a fixed capacity. If it fills (because the subscriber's network/consumer can't keep up), the publisher disconnects that subscriber rather than either blocking (which would violate 2.2's hard rule) or silently dropping individual messages (which would violate the "no gaps without detection" principle from 1.1 — a disconnect is an honest signal, a silently dropped message is not). A disconnected client can reconnect and receive a fresh snapshot per 2.4, cleanly recovering. This is a real pattern used in production market data systems, not a simplification unique to a personal project.

### 3.5 The publish call stays on the engine thread; delivery does not

Restated from 2.2 because it's the most important system-defining decision in this phase: `MarketDataPublisher::publish()` is called synchronously from the matching engine's thread and must do the minimum possible work (essentially, an in-memory queue push per subscriber) before returning. All actual I/O — serializing to JSON, writing to a socket — happens on the connection's own async path, decoupled from the matching thread. Getting this wrong (e.g. serializing JSON or writing to sockets directly inside `publish()`) would silently reintroduce the exact problem Phase 2 solved: one slow or misbehaving client degrading matching latency for everyone, including symbols that client isn't even subscribed to if you're not careful about isolation.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **No changes to `MatchingEngine` itself.** All of this phase's work happens in the actor/publisher layer wrapping it, consistent with the Phase 1/Phase 2 boundary discipline you've already established. If you find yourself wanting the engine to know about subscribers, that's a sign of a leaky abstraction — publishing happens *after* `submit_order()` returns, driven by its result, not from inside it.
- **No cross-symbol aggregation yet** (e.g. a combined "all symbols" ticker tape, or a sorted-by-volume leaderboard). Each symbol's feed is independent; combining them is a client-side or later-phase concern.
- **No historical replay / query-past-data.** A subscriber gets a snapshot of *current* state plus everything from now forward. "Give me last hour's trades" is a persistence/database concern, out of scope here.

### 4.2 Soft constraints worth respecting anyway
- Reuse the JSON message style from Phase 2's order-entry protocol (flat, explicit `type` field) for market data messages too — consistency here makes your eventual UI/client code simpler, since it's parsing one style of message throughout, not two.
- Log subscribe/unsubscribe/disconnect events, same as you logged order lifecycle in Phase 2 — this pairing (order events + market data events, both logged) is what makes debugging "why didn't my test client see this trade" tractable later.

### 4.3 Forward-compatibility constraints
- Keep `MarketEvent` as a structured type (2.1), not something you serialize to JSON immediately at the point of publication — this is what lets you add a second serialization format later (e.g. a compact binary encoding, closer to real ITCH-style feeds) as a Phase 5 stretch goal, without touching the publisher or actor logic at all.
- Don't hardcode "top N levels" as a constant baked into the snapshot logic — make it a parameter, since your future UI (Phase 4) and any bots you write later may reasonably want different depth.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions (on top of Phase 2)
- **Boost.Beast** — WebSocket support built on Asio; since you already have Asio from Phase 2, this is an incremental addition, not a new dependency family.
- No new JSON library needed — reuse `nlohmann/json` from Phase 2 for market data message serialization too.

### 5.2 Expected resource footprint
- **Per-subscriber memory:** dominated by the bounded outbound queue (3.4) — if you cap it at, say, a few hundred messages and each message is a couple hundred bytes of JSON, that's well under a megabyte per subscriber. Trivial at personal-project scale even with dozens of simultaneous subscribers.
- **CPU cost of publishing:** the in-engine-thread part of `publish()` (2.2) should be O(number of subscribers to that symbol) for the queue-push loop — for realistic personal-project subscriber counts (single digits to a few dozen), this is negligible next to the matching logic itself. The JSON serialization work happens off the engine thread (3.5), so it doesn't compete with matching latency regardless of how many subscribers you have.
- **Threading:** no new *dedicated* threads required beyond what Phase 2 already introduced — WebSocket connections run on the same Asio `io_context` thread pool as order-entry connections did, since both are just async I/O from Asio's perspective.

### 5.3 Effort/time budget
- Research (Section 1): half a day to a day — WebSocket/Beast specifically, if you haven't used it before, is the main new surface area; the pub/sub pattern itself is conceptually simple and won't take long to internalize
- Design (Section 2): half a day — the trickiest part to get right on paper is the snapshot-atomicity subtlety in 2.4 (subscribing going through the same queue as orders); work through that carefully before coding, since a subtle race here is the kind of bug that only shows up intermittently under real concurrent load
- Implementation: moderate — you're extending existing actors rather than building a new core, so this should be noticeably faster than Phase 2's implementation effort, assuming Phase 2's actor/queue pattern is solid to build on

---

## 6. Success Criteria for Phase 3

You're done — and ready to move to Phase 4 — when:
1. Two or more subscriber clients, connected simultaneously, receive an identical, correctly-ordered stream of trade and book-update events for a symbol they're subscribed to
2. A client subscribing mid-session receives an accurate snapshot followed by a gap-free incremental stream — verified by checking sequence-number contiguity, not just "the numbers looked reasonable"
3. A deliberately slow/stalled subscriber does not measurably affect matching latency or delivery to other subscribers — verified by testing it directly, not assumed
4. You can explain why `publish()` running on the matching engine's thread must stay fast, and what specifically could go wrong if that discipline were violated
5. The market data path and the order entry path (Phase 2) are cleanly separate transports/protocols, but both are driven off the same underlying `SymbolEngineActor` event flow — not two independent, duplicated implementations
