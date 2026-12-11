# Phase 13 Build Plan — The Human Application Layer (Sign-up, Play, Human-Paced Season)

**Scope:** The user-facing product that finally sits on top of everything: a person signs up, logs in, is automatically granted £2,000 onboarding funds, and trades club shares against a live market of bots — then drives the season forward at their own pace, gameweek by gameweek, via an explicit two-step rhythm (an open trading window, then a human-triggered resolve). Built with the fewest possible external dependencies: the existing C++ exchange server *is* the backend, self-hosted bare-minimum auth, and in-memory state (with a clean, deferred path to durability via the Phase 8 event log).

**Definition of done:** A new user can register and log in over the web, receive £2,000 automatically, place buy/sell orders that match against live bot activity, and step through gameweeks one at a time — trading freely during each open window, then clicking to resolve that gameweek (locking dividends, playing matches, paying out) — with the human and the bots all trading as ordinary clients of the same exchange, and the whole thing running from the C++ process with no third-party services.

**Dependency:** Phases 1–12 complete. This phase adds a thin auth/session layer and a human-facing frontend, and converts Phase 7's run-to-completion season loop into a human-driven, advance-on-command state machine. The exchange, custody ledger, dividend engine, bots, MM, and observer feed are all reused as-is.

---

## 1. Research Phase

### 1.1 The core architectural shift: human-in-the-loop pacing, not autonomous run-to-completion

Everything from Phase 7 onward assumed a season plays through by itself — the `SeasonSimulator` advances its own clock start to finish. The defining new requirement here is that the season must *pause and wait for a person* between gameweeks. This is the single biggest conceptual change in the phase, and most of the design (Section 2.3) is about converting that autonomous loop into a state machine the human advances one transition at a time. Understand this before anything else: it's not "add a UI to the simulator," it's "invert who owns the clock."

### 1.2 Minimal self-hosted auth concepts (matching your "bare minimum, local only" choice)
- **Password hashing** — even for bare-minimum local auth, never store plaintext passwords. A single well-established hashing approach (bcrypt or Argon2, both available as small self-contained C++ libraries, or a vetted single-header implementation) is the one place "bare minimum" should still mean "done correctly," because password handling done wrong is the kind of thing that's embarrassing to retrofit and trivial to get right up front. This is a small, self-contained dependency, not a third-party *service* — consistent with your constraint.
- **Session tokens** — on successful login, issue a random opaque token (a securely-generated random string), store it server-side in memory mapped to the account, and have the browser send it back (via a cookie or an `Authorization` header) on subsequent requests. This is a few dozen lines, no framework needed, and matches "local, single-user-ish" perfectly.
- **What you're deliberately NOT building** (per your answer): no email verification, no OAuth, no password reset flow, no multi-factor. Scope discipline — these are real features for a real public launch, explicitly out of scope for this stage.

### 1.3 Serving a web app from the existing C++ server
- Your Boost.Beast infrastructure (in place since Phase 3 for WebSocket market data) also does HTTP — research its HTTP request/response handling enough to serve static files (the frontend HTML/JS/CSS) and handle a handful of JSON API endpoints (register, login, submit order, advance gameweek). This means one process serves everything: no separate web server, no reverse proxy, no Node tier. Directly serves your minimal-dependencies goal.
- The human's live market data and order flow reuse the exact WebSocket channels already built — the browser client here is a close cousin of Phase 4's trading UI, differing mainly in that it's now backed by a real account (auth) and drives the gameweek clock.

### 1.4 Explicitly out of scope for this research pass
Don't research production web concerns (HTTPS/TLS termination, rate limiting, CSRF hardening, horizontal scaling) — "local only" per your answer means these are genuinely not needed yet; note them as real pre-public-launch work (Section 4.3) without spending effort now. Don't research heavyweight frontend frameworks — consistent with Phases 4 and 8, plain HTML/JS is the right fit and adds no build step.

---

## 2. Design Phase

### 2.1 The exchange process as the whole backend

```
Single C++ process (the exchange server, already built)
   ├── Existing: matching engine, custody ledger, dividend engine, bots, MM, observer feed
   ├── NEW: AuthService        — register/login, password hashing, in-memory session store
   ├── NEW: HttpApi            — static file serving + JSON endpoints, over existing Beast
   └── NEW: GameweekController  — the human-driven season state machine (2.3)
```

No new process, no database service, no external API tier. The three new components are all thin layers over infrastructure that already exists. This is the payoff of twelve phases of "everything is a client of the exchange" — the human slots in as one more client, and the only genuinely new backend surface is auth + a handful of HTTP endpoints + the pacing state machine.

### 2.2 Account creation & onboarding

```
POST /register {username, password}
    → AuthService: reject if username taken; hash password; create account
    → CustodyLedger: create account with £2,000 starting cash (the onboarding grant)
    → issue session token, return it
    → the account is now a first-class participant, indistinguishable to the
      exchange from a bot — it holds cash and positions in the same ledger,
      trades through the same gateway, subject to the same margin/short rules
```

The £2,000 grant is just a custody-ledger account initialization with a fixed starting balance — the same mechanism that seeds bots (Phase 6), with a fixed human-onboarding value rather than a distribution draw. One deliberate decision to note: the human's starting cash is a *fixed* £2,000, not drawn from Phase 11's log-normal distribution — a human should get a predictable, fair onboarding amount, not a random whale-or-minnow draw.

### 2.3 The GameweekController — the human-driven season state machine

This is the heart of the phase. Per your "both" pacing choice, each gameweek is a two-phase cycle the human advances explicitly:

```
State: PRE_SEASON
   → (human clicks "Start season") → opens GW1 trading window

State: TRADING_WINDOW (gameweek N open)
   → Bots trade live in real-time against the human (2.4).
   → Human places buy/sell orders freely against live, moving prices.
   → Market data streams to the human's UI exactly as it would to the observer.
   → This state persists until the human is ready — the clock waits for them.
   → (human clicks "Play gameweek N") → transition to RESOLVING

State: RESOLVING (gameweek N)
   → 1. Lock dividends: snapshot all positions (human + bots) per Phase 6 §2.5
   → 2. Play the matches: SyntheticWorldSimulator generates GW N results (Phase 7)
   → 3. Bots react to results (belief updates, Phase 7) — a brief post-result
        reaction window so prices move on the news before payout
   → 4. Pay dividends from the pool (Phase 11), settle shorts, run margin checks
   → 5. Emit all resulting events to the observer/recording (Phase 8)
   → (automatic on completion) → opens GW N+1 trading window, back to TRADING_WINDOW

State: SEASON_COMPLETE (after GW38 resolves)
   → Final net-worth leaderboard; human sees their season result.
```

The critical property: **the human owns every transition out of `TRADING_WINDOW`.** The season cannot advance past a trading window without an explicit human action. Between windows, during `RESOLVING`, the steps run automatically as a batch (the human isn't making decisions mid-resolution — they've committed to playing the gameweek). This exactly realizes your "live-trading window, then a resolve step, human controls pacing" choice.

### 2.4 Bots during the human's trading window

Per your pacing choice, bots trade live *alongside* the human during `TRADING_WINDOW`, not just at resolve time. This needs a real (but simple) decision about bot timing, since bots were previously driven by the autonomous simulator clock:

- During an open trading window, bots run on a **wall-clock cadence** (e.g. each bot reassesses and possibly trades every few real seconds), so the human sees a living, moving market to trade against — prices shift, the book refreshes, other participants are visibly active. This reuses each bot's existing event-driven + periodic decision logic (Phase 7 §2.4) — only the clock source changes, from simulated-fast to real-time-during-windows.
- The human isn't racing the bots at HFT speed (that wouldn't be fun or fair) — the cadence is tuned so a human placing considered orders participates meaningfully, not one where bots pick off every move before the human can click.

This is a clean reuse: bots don't need new strategy logic, only a new clock driver for the windowed-live context, sitting alongside the fast-forward driver used in headless Phase 7 runs.

### 2.5 The human's frontend

A close cousin of Phase 4's trading UI (reuse heavily), plus account context and the gameweek control:

- **Auth screens** — register / login (minimal, two fields)
- **Portfolio panel** — cash, holdings, net worth, live-priced (reuses Phase 6 custody data + Phase 3 prices, exactly like the observer's leaderboard row but for one account)
- **Market panel** — the 20 clubs, live prices, sparklines (reuse Phase 8's market panel)
- **Trade panel** — buy/sell form against a selected club (reuse Phase 4's order entry, now authenticated and account-backed)
- **Gameweek control** — the prominent "Play gameweek N" button, current-window status, and a clear indication of which state (2.3) the season is in
- **Result view** — after each resolve: what happened in the matches, what dividends the human received, how their net worth and rank changed

### 2.6 The in-memory persistence seam (and its deferred durability path)

Per your "in-memory for now" choice: accounts, sessions, positions, and season state all live in process memory. If the process restarts, it all resets — accepted for this stage.

The clean part, flagged in the framing above: **the Phase 8 event log already is a full, replayable history.** So when durability is wanted later, it's not a new subsystem — it's "on startup, replay the recording to reconstruct state," which is the exact `SeasonRecording` projection machinery Phase 8 already built (and the same startup-replay pattern Phase 5 used for benchmarking). Design the in-memory state now so it's *reconstructable from the event log* rather than holding any state that only exists in RAM and nowhere in the log — that single discipline is what keeps the durability upgrade a small, additive change rather than a retrofit. (Auth credentials are the one exception — passwords/sessions aren't market events and would need their own small persistence when that day comes; a flat file is enough, per your minimal-dependency constraint.)

### 2.7 Test plan (design before implementing)

- Register → verify account created, password stored only as a hash (never plaintext), £2,000 credited, session token issued
- Login with correct/incorrect password → verify correct accept/reject, session token behavior
- Authenticated order submission → verify the human's order reaches the same `OrderRouter` as a bot's, matches correctly, and updates the human's custody position
- Unauthenticated order attempt → verify rejection (no trading without a valid session)
- Trading-window liveness → verify bots actively trade during an open window and the human sees prices move
- Gameweek resolve sequence → verify the full RESOLVING chain (lock → matches → bot reaction → payout → settle → next window) runs in order and the human cannot skip or reorder it
- Human owns pacing → verify the season never advances out of a trading window without an explicit human action
- Full human-played mini-season (a few gameweeks) → verify the human's final net worth and rank are correct against hand-checked expected values, and that the human competes in the same leaderboard as the bots
- State reconstructability → verify (as a design check, even before durability is built) that all market state could be rebuilt from the event log, i.e. no market state exists only in RAM

---

## 3. System-Defining Decisions

### 3.1 The exchange process is the entire backend — no separate web/API/database tier

The decision that makes your minimal-dependencies goal achievable: HTTP serving, auth, the API, and the human client all run in or connect to the single existing C++ process. This is only possible because of the "everything is a client" discipline held since Phase 4 — the human needs no special backend, just an account and the same gateway everyone else uses.

### 3.2 The human is an ordinary exchange client — same rules, same gateway, same ledger

No special-casing. The human's orders go through the same order-entry path, the same margin and short-selling rules (Phase 10), the same transaction fees (Phase 11), the same custody ledger (Phase 6) as every bot. This keeps the market fair and the code path singular — the human competes on genuinely equal terms, which is also what makes "highest net worth at season end" a meaningful result for them.

### 3.3 The human owns the season clock during trading windows

Restated as the core pacing decision: the `GameweekController` cannot leave a `TRADING_WINDOW` without explicit human action. This inverts Phase 7's autonomous clock ownership specifically for human-played sessions — and cleanly coexists with headless Phase 7 runs, which simply use an auto-advancing driver instead of waiting for a human. Same state machine, different transition trigger.

### 3.4 Bare-minimum auth, done correctly where it counts

Per your choice: no email/OAuth/MFA, but passwords are still properly hashed and sessions properly random. "Bare minimum" governs *scope* (which features exist), not *correctness* (whether the ones that exist are done right) — the one non-negotiable within the minimal scope is never storing a recoverable password.

### 3.5 In-memory now, durability-ready by construction

Restated from 2.6: accept in-memory volatility for this stage, but hold the discipline that all market state is reconstructable from the Phase 8 event log — so the eventual durability upgrade is "replay on startup," not a rebuild. This is a near-zero-cost decision now that saves a real retrofit later, in the same spirit as the forward-compatibility discipline that's paid off repeatedly across earlier phases.

---

## 4. Amendments to Prior Phases

- **Phase 6:** account initialization gains a fixed-£2,000 human-onboarding path alongside the existing bot-seeding path (2.2) — small addition, same underlying mechanism.
- **Phase 7:** the `SeasonSimulator`'s clock ownership is generalized — its existing autonomous run-to-completion driver stays for headless runs, and a new human-driven driver (the `GameweekController`, 2.3) is added for played sessions. Bots gain a wall-clock cadence driver for live trading windows (2.4) — no strategy-logic change, only a new clock source. This is additive; headless simulation is untouched.
- **Phase 8:** the observer feed and recording are reused directly; the human's played season produces a recording exactly like a headless run, meaning the observer dashboard can watch (or replay) a human-played season for free.
- **Phases 1–5, 9–12:** no changes. The matching engine, networking, market data, MM, and all the economic machinery are reused as-is — the human is just another client of all of it.

---

## 5. Resource Consumption & Environment

### 5.1 Build environment additions
- **A password-hashing library** — a small, self-contained bcrypt/Argon2 implementation (single-header or minimal), the one genuine new dependency, and a local library not a service.
- **No web framework, no database service, no API tier** — HTTP serving reuses Boost.Beast (already present since Phase 3). This is the whole point of the architecture.

### 5.2 Expected resource footprint
- Negligible beyond what's already running. Serving a handful of static files and JSON endpoints, plus an in-memory session map for a small number of users, adds essentially nothing to a process already running the exchange, bots, and MM. The wall-clock bot cadence during trading windows (2.4) is actually *lighter* than headless fast-forward, since it's deliberately paced to human speed rather than running flat out.
- In-memory state for a small user count is trivial; this is explicitly a low-user-count stage per your framing.

### 5.3 Effort/time budget
- Research (Section 1): half a day — mostly Beast's HTTP serving specifics and settling on a password-hashing library; the auth concepts themselves are simple at this scope
- Design (Section 2): a day — the `GameweekController` state machine (2.3) and the bot wall-clock cadence during trading windows (2.4) deserve the most care, since they're the genuinely new behavior; the auth and API pieces are well-trodden and quick to specify
- Implementation: moderate — the auth/API/serving layer is straightforward, the frontend reuses Phases 4 and 8 heavily, and the real new work is the gameweek state machine and giving bots a live-during-window clock. Budget dedicated time for the full human-played mini-season test (2.7), since it's the first time a human and the entire bot/economic apparatus run together in one paced loop, and integration seams between "human-driven pacing" and "previously-autonomous simulator" are where surprises will surface

---

## 6. Success Criteria for Phase 13

You're done when:
1. A new user can register, log in, and is automatically holding £2,000, entirely through the web app served by the C++ process — no third-party service involved
2. The human can place orders that match live against bot activity, with their cash and holdings updating correctly in the same custody ledger the bots use
3. Each gameweek follows the two-step human-paced rhythm — an open trading window the human trades in freely, then a human-triggered resolve that locks, plays, and pays out — and the season never advances past a window without the human's explicit action
4. Bots visibly trade alongside the human during open windows, producing a living market to trade against, not a static one
5. A full human-played mini-season produces a correct final net worth and leaderboard rank for the human, competing on equal terms with the bots
6. All market state is reconstructable from the Phase 8 event log (verified as a design property now), so the deferred in-memory→durable upgrade is a replay-on-startup change rather than a retrofit
7. The only new external dependency introduced is a local password-hashing library — no web framework, no database service, no external API
