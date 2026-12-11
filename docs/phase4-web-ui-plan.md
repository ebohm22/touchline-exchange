# Phase 4 Build Plan — Web UI

**Scope:** A browser-based interface that lets you *see* the exchange working — a live order book depth ladder, a trade tape, and a simple form to submit orders — and lets you *act* on it. This phase is explicitly a consumer of Phases 2 and 3, not a new core system. Its job is to make the engine's behavior visible and interactive, nothing more — resist scope creep here (see 4.1).

**Definition of done:** You can open the UI in a browser, watch the order book update live as trades happen (from your own orders or from bot/test-client activity elsewhere), submit an order through the form, and see it reflected in the book and trade tape in real time, with correct behavior if the connection drops and reconnects.

**Dependency:** This phase assumes Phase 3's WebSocket market data feed (snapshot + sequenced incremental updates) is working, and Phase 2's order routing (`OrderRouter` / per-symbol actors) is working. It also requires one new piece of server-side work before any frontend code — see 3.1 — because of a constraint that's easy to miss until you hit it directly.

---

## 1. Research Phase

### 1.1 The constraint that shapes this whole phase: browsers can't open raw TCP sockets

This is worth stating plainly before anything else, because it directly affects your architecture, not just your frontend code. Phase 2's order-entry protocol was deliberately built on plain TCP (a reasonable choice at the time — see Phase 2, Section 3.2, which flagged this exact tradeoff). A browser's JavaScript environment has no API for raw TCP sockets — it can only speak HTTP or WebSocket. So order submission from the browser cannot talk to your Phase 2 TCP server directly; you need a browser-reachable entry point. Market data doesn't have this problem — Phase 3 already chose WebSocket specifically anticipating this (Phase 3, Section 3.2). Understanding this asymmetry between the two phases is the first real research task here, and it drives the system-defining decision in Section 3.1.

### 1.2 Frontend concepts to understand
- **WebSocket client API in the browser** (`new WebSocket(url)`, `onmessage`, `onopen`, `onclose`) — this is standard and well-documented; you don't need a library for basic usage.
- **Client-side state reconstruction from a snapshot + incremental stream.** This is conceptually the same pattern Phase 3 built server-side, just mirrored in JavaScript: receive a snapshot, store it as a local data structure, apply each subsequent sequenced update to it, render whatever the current state is. Understand this as "the same idea, second implementation" rather than a new concept — it should feel familiar from having just built the server side of it.
- **Rendering a depth ladder.** A price-sorted list of (price, aggregate quantity) rows per side, re-rendered (or diffed) on every book update. At personal-project data rates (dozens of updates per second at most, not thousands), you don't need to worry about rendering performance — any reasonable approach works.
- **Reconnection handling.** What does the UI do if the WebSocket drops? At minimum: detect `onclose`, attempt to reconnect, and re-subscribe (fetching a fresh snapshot) rather than trying to resume a sequence number from before the disconnect — simpler and more robust than tracking reconnection gaps precisely.

### 1.3 Technology choices to research before deciding (Section 3.3 makes the call)
- **Plain HTML/CSS/JS vs. a framework (React, etc.).** Understand the tradeoff: plain JS means zero build tooling (open an HTML file, done) but you hand-manage DOM updates; React gives you declarative rendering for the frequently-changing book ladder but adds `npm`/bundler setup. Both are legitimate — the decision in 3.3 is about fit for *this* project's priorities, not which is "better" in general.
- **A minimal charting approach**, if you want a live price chart in addition to the depth ladder and trade tape. You don't need a heavyweight charting library — a `<canvas>` element with manual drawing, or a small library like Chart.js, are both proportionate to this project's scale. Research just enough to make the call in Section 3.4.

### 1.4 Explicitly out of scope for this research pass
Don't research authentication/login systems, mobile-responsive design, or production frontend deployment (CDNs, build pipelines, etc.) — none of that serves the learning goal of this project. Don't research charting libraries deeply if you're leaning toward skipping the price chart for v1 (see 3.4) — no point researching something you're not building yet.

---

## 2. Design Phase

### 2.1 Overall shape

```
Browser
  ├── WebSocket connection #1 → Market Data feed (Phase 3, unchanged)
  │      receives: snapshot, trade, book_update messages
  │      maintains: local order book state, trade tape (last N trades)
  │
  ├── WebSocket connection #2 → Order Entry Gateway (NEW — see 3.1)
  │      sends: new_order, cancel
  │      receives: ack, fill, reject
  │
  └── UI components, all pure consumers of the above two streams:
         - Depth ladder (bids/asks, price-sorted)
         - Trade tape (scrolling list of recent trades)
         - Order entry form (side, price, qty, symbol → submit)
         - Connection status indicator (connected / reconnecting)
```

Two separate WebSocket connections, not one multiplexed connection — this keeps market data (high frequency, read-only, no reply needed per message) and order entry (low frequency, needs request/response correlation for acks) as clean, independently reasoned-about streams, mirroring the separation Phase 2 and Phase 3 already established server-side. Don't merge them for the sake of "fewer connections" — the separation is doing real conceptual work.

### 2.2 Client-side book state

Mirror the server's snapshot+incremental pattern in JavaScript:

```javascript
let book = { bids: new Map(), asks: new Map(), lastSequence: null };

function applySnapshot(msg) {
  book.bids = new Map(msg.bids);   // [[price, qty], ...] → Map
  book.asks = new Map(msg.asks);
  book.lastSequence = msg.sequence;
  render();
}

function applyUpdate(msg) {
  if (msg.sequence !== book.lastSequence + 1) {
    // gap detected — don't try to patch around it, just resync
    resubscribe();
    return;
  }
  const side = msg.side === 'bid' ? book.bids : book.asks;
  if (msg.qty === 0) side.delete(msg.price); else side.set(msg.price, msg.qty);
  book.lastSequence = msg.sequence;
  render();
}
```

The gap-detection branch is doing exactly what Phase 3's design anticipated (Phase 3, Section 1.1: sequence numbers exist so subscribers can *detect* loss, not just receive a firehose) — this is that client-side payoff. Keep the resync path simple: on a detected gap, just re-subscribe from scratch and let the server send a fresh snapshot, rather than trying to build a more clever partial-recovery mechanism. Simple and correct beats clever here.

### 2.3 Order entry gateway (server-side addition this phase requires)

Per 3.1, add a WebSocket endpoint (via the Boost.Beast dependency you already brought in for Phase 3) that:
1. Accepts `new_order` / `cancel` messages from a browser client, in the same JSON shape as Phase 2's TCP protocol
2. Translates them into the same internal `Order` struct
3. Calls `OrderRouter::route()` **directly, in-process** — not by proxying to the existing TCP listener over a loopback socket

That third point matters: it confirms that `OrderRouter` (Phase 2, Section 2.3) is genuinely transport-agnostic — any entry point (TCP for scripts/bots, WebSocket for browsers) can call into the same routing layer. If you find yourself needing to duplicate order-validation or routing logic between the TCP handler and this new WebSocket handler, that's a signal to extract shared logic into a common function both call, rather than let it drift into two parallel implementations.

### 2.4 Own-order identification

The UI should be able to visually distinguish "my order" from "everyone else's activity" in the depth ladder and trade tape. Since there's no real authentication in this project (see 3.5), generate a random client ID in the browser on page load (e.g. a UUID stored in memory, not even needing `localStorage` persistence for v1), tag outgoing orders with it, and have the order entry gateway echo it back on acks/fills so the UI can highlight its own activity.

### 2.5 Test plan (design before implementing)

- Open the UI, verify the depth ladder renders correctly from the initial snapshot
- Trigger a trade from a separate test client (script, not the UI) — verify the ladder and trade tape update live, without a page refresh
- Submit an order through the UI form — verify it appears correctly in the book if it rests, or produces a visible fill if it crosses
- Kill the market data WebSocket connection deliberately (e.g. restart the server) — verify the UI detects the disconnect, shows a reconnecting state, and recovers with a correct fresh snapshot once the server is back
- Open two browser tabs simultaneously — verify both show consistent, identical book state at all times
- Deliberately feed a corrupted/out-of-order sequence to the client logic (a manual test, not necessarily automated) — verify the gap-detection/resubscribe path in 2.2 actually triggers rather than silently rendering incorrect state

---

## 3. System-Defining Decisions

### 3.1 Order entry needs a new WebSocket gateway; market data does not

This is the decision that falls directly out of 1.1. Market data reuses Phase 3's existing WebSocket feed unchanged — no new server work needed there. Order entry needs a new endpoint because Phase 2's existing one is plain TCP, unreachable from a browser. Build this as a **new WebSocket listener added to the same server process**, calling into `OrderRouter` directly (2.3) — not as a separate proxy process, and not by ripping out Phase 2's TCP listener (scripts, bots, and test clients still legitimately want plain TCP; there's no reason to force everything through a browser-oriented transport).

### 3.2 Two WebSocket connections, not one

Decided in 2.1. The alternative — multiplexing order entry and market data over a single connection with a `channel` field on every message — is a legitimate design too, but it couples two streams with different traffic patterns and different failure-handling needs (a market data disconnect should trigger "resync the book"; an order-entry disconnect should trigger "stop letting the user submit until reconnected," a different concern) for no real benefit at this scale. Keep them separate.

### 3.3 Frontend technology: plain HTML/CSS/JS, no framework, no build step

**Recommendation, given this project's stated priorities:** plain JavaScript, loaded directly in an HTML file, no bundler, no `npm install` step. Rationale: your learning goals for this whole project (stated at the start) are matching engines, concurrency, and networking — the backend. The UI's explicit job (restated from your original Phase 4 scoping) is to make that backend's behavior *visible*, not to be a polished product or a second major learning project in frontend framework tooling. A depth ladder and trade tape are simple enough (list rendering, re-rendered on each update) that React's benefits — mainly, efficient diffing for complex, deeply nested state — aren't earning their setup cost here. If you later want to practice React specifically, that's a legitimate reason to swap this piece out, but don't let it happen by default/inertia when a `<script>` tag and some DOM updates do the job.

### 3.4 Skip the price chart for v1

The depth ladder and trade tape already demonstrate live price discovery working correctly — that's the actual point of this phase. A price chart is a nice-to-have that adds a real chunk of implementation and library-research time (per 1.3) without teaching you anything new about the exchange itself; it's charting library skills, not systems skills. **Recommendation: leave it out of v1**, note it as a stretch addition once the core UI (ladder + tape + order form) is solid, and revisit only if you want it for its own sake.

### 3.5 No authentication; a per-session random client ID is enough

Building real auth (login, sessions, credentials) is a legitimate engineering domain but an entirely different one from what this project is teaching, and it would be scope creep relative to your stated goals. The random client-ID approach in 2.4 gives you "distinguish my orders from others" for free, which is all this phase actually needs.

---

## 4. Constraints

### 4.1 Hard constraints for this phase
- **The UI is a pure consumer.** It must not contain any matching, pricing, or book-reconstruction logic that the server doesn't already provide the data for — if the UI ever needs to "guess" at state, that's a sign a server-side message is missing, not a reason to add client-side inference logic.
- **No new order types or trading logic introduced here.** Whatever order types Phase 1/2 support, the form exposes — this phase doesn't add new engine capability, only a way to see and drive the existing one.
- **No production concerns** (HTTPS/WSS, CORS hardening, deployment) — this runs locally, for you, during development. Note these as things a "real" version would need (Section 4.3) without spending effort on them now.

### 4.2 Soft constraints worth respecting anyway
- Cap the trade tape's rendered history (e.g. last 100 trades) rather than letting it grow unbounded in the DOM for a long-running session — cheap to add now, avoids a slow memory leak later that would otherwise be a confusing thing to debug.
- Keep the order entry gateway (2.3) as a thin translation layer only — if you notice it accumulating actual business logic (validation beyond basic shape-checking, etc.), that logic belongs in `OrderRouter` or the engine layer, reachable by every transport, not duplicated here.

### 4.3 Forward-compatibility notes (not building now, just not precluding)
- If you ever wanted multiple competing UIs or a mobile client, the two-WebSocket-connection design (3.2) and the transport-agnostic router (2.3) already support that — no redesign needed, just new clients speaking the same protocols.
- Real authentication, if ever added, would slot in at the order entry gateway (2.3) as an additional check before calling `OrderRouter::route()` — worth knowing where it would go, without building it now.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment
- **No new backend dependencies** beyond what Phase 3 already introduced (Boost.Beast is reused for the new order-entry WebSocket endpoint, same as market data).
- **Frontend: none, by design (3.3).** A single `.html` file with inline or linked `.js`/`.css`, opened directly in a browser or served via any trivial static file server (even `python3 -m http.server` from the same machine is enough for local development). If you later change your mind and want React, that's the point you'd introduce Node/npm and a bundler (Vite is the lightest-weight modern option) — but that's a deliberate future decision, not a default.

### 5.2 Expected resource footprint
- **Browser memory:** trivial — a bounded trade tape (4.2), a book with realistically a few dozen price levels per side, well under a megabyte of JS heap for the whole application state.
- **Network:** at personal-project trading volumes, WebSocket message rates are low (well under what a browser or home network would notice) — no bandwidth concerns worth engineering around.
- **Server-side addition:** one more WebSocket listener (2.3) on the existing Asio `io_context` thread pool — no new threads required, since it's async I/O like everything else added since Phase 2.

### 5.3 Effort/time budget
- Research (Section 1): half a day — mostly the WebSocket client API and confirming the technology-choice reasoning in 3.3, both of which are quick if you're not evaluating a framework deeply
- Design (Section 2): a few hours — this phase's design is more straightforward than Phases 2/3, since it's largely mirroring patterns you've already built server-side, just in a browser
- Implementation: expect this to be the *fastest* phase so far relative to how visually complete it looks — because the hard problems (correctness of matching, concurrency safety, sequenced fan-out) were solved in Phases 1–3, and this phase is substantially "render some JSON messages as HTML," which is inherently less error-prone than the systems work before it
- The order entry gateway (2.3) is the one piece of *server* work in this phase — budget a bit of dedicated time for it even though the rest is frontend, since it's still new backend surface area with its own small test plan (2.5)

---

## 6. Success Criteria for Phase 4

You're done — and the "full system" you originally scoped this project as is complete — when:
1. The depth ladder and trade tape update live in the browser, driven entirely by real server events, with no polling or manual refresh
2. Submitting an order through the UI correctly reaches the matching engine (via the new gateway → existing `OrderRouter`) and its effects are visible in the same live view
3. A dropped and restored connection recovers cleanly to correct state via resubscription, without requiring a page reload
4. Two simultaneously open browser tabs show consistent state with each other at all times
5. You can explain why order entry needed a new gateway while market data didn't — and why that gateway calls `OrderRouter` directly rather than proxying over the existing TCP listener
6. Nothing in the UI layer contains logic that duplicates or second-guesses what the server already computed — the browser is a faithful renderer of server state, not an independent source of truth
