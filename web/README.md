# my-exchange web UI

A browser front-end that makes the exchange visible and interactive: a live
depth ladder, a trade tape, and an order-entry form. It is a **pure consumer**
of the server's two WebSocket streams — it contains no matching, pricing, or
book-reconstruction logic beyond replaying the server's own snapshot+increment
protocol.

## Streams it consumes

| Stream        | Default port | Direction | Messages |
|---------------|--------------|-----------|----------|
| Market data   | `9001` (WS)  | in        | `snapshot`, `book_update`, `trade` |
| Order entry   | `9002` (WS)  | in/out    | out: `new_order`, `cancel`; in: `ack`, `fill`, `reject` |

Two separate connections by design: market data is a high-frequency read-only
feed; order entry is low-frequency request/response.

## Running it locally

1. Start the exchange (from the repo root, so it finds `config/symbols.json`):

   ```sh
   ./build/debug/exchange_server_main
   # order entry TCP 9000 · market data WS 9001 · order-entry WS 9002
   ```

2. Serve these files (any static server works — no build step needed):

   ```sh
   cd web && python3 -m http.server 8080
   ```

3. Open <http://localhost:8080> in a browser. Pick a symbol, submit orders, and
   watch the ladder and tape update live. Open a second tab to confirm both
   show identical book state.

The UI targets `ws://<host>:9001` and `ws://<host>:9002`. If you run the server
on different ports, edit the two URLs at the top of `app.js`. `SYMBOLS` there
mirrors `config/symbols.json` — keep them in sync if the registry changes.

## What "my own activity" means here

There is no authentication. Every row in **My activity** is
definitionally this tab's own order: it arrived on this tab's private
order-entry connection. Orders carry a per-tab `client_tag` so acks/fills can be
tied back to the exact submission. A level in the ladder where this tab holds a
resting order is marked with a dot — the shared market-data book is aggregated
per level (it exposes no per-order identity), so the UI marks *that a level is
mine*, never *how much of it* is.

## Season observer dashboard (`observer.html`)

A second, **read-only** page: the spectator view of a whole
simulated season — full leaderboard, every trade with both account
identities, holdings, results, dividends — with a scrub bar that replays any
moment. It never submits anything; its only inputs are the observer feed and
recording files.

Two ways to feed it (same data, same code path):

- **Live** — run a season serving the observer feed, then click *Connect
  live* (the page defaults to `ws://localhost:9003`):

  ```sh
  ./build/debug/src/sim/season_sim --observer-port 9003 --pace-ms 5
  # --pace-ms slows the season to a watchable speed; omit for full speed.
  # The feed keeps serving after the season ends — Ctrl-C to exit.
  ```

- **Replay** — record a season to a JSON-lines file, then *Load recording…*
  (no server process needed at all):

  ```sh
  ./build/debug/src/sim/season_sim --record season.jsonl
  ```

The scrub bar is the whole model: **LIVE** pins the view to the newest event;
dragging (or the GW buttons) parks it at any historical sequence number, and
every panel re-projects from the event log to exactly that moment. Charts are
Chart.js from a pinned CDN — still no build step.

## Playing a season (Phase 13)

`play.html` is the human application: register/login (Argon2-hashed password,
session token), a fixed £2,000 grant, live trading against the bot fleet, and
the gameweek control. It is served BY the exchange process itself — no static
server needed:

```sh
./build/debug/src/sim/season_play --http-port 8080   # from the repo root
# then open http://localhost:8080/
```

The page talks to the same-origin JSON play API (`/api/*`, bearer token) for
auth/portfolio/pacing, and to the public market-data WebSocket (port printed
at startup) for the live book and tape. It remains a pure consumer: no money
is ever computed in the browser. Useful flags: `--bots N`, `--cadence-ms N`
(bot round pace inside a trading window), `--gameweeks N`, `--human-cash CENTS`,
`--mm`, `--margin`, `--economy`, `--observer-port N` (spectate the same season
with observer.html).
