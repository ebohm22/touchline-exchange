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
