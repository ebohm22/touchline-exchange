"use strict";

// my-exchange web UI. A pure consumer of two server streams:
//   1. Market data  (WebSocket, port 9001) -- read-only book + trades.
//   2. Order entry  (WebSocket gateway, port 9002) -- submit/cancel.
// No matching, pricing, or book-reconstruction logic lives here beyond
// replaying the server's own snapshot+increment protocol.

// ---- configuration ---------------------------------------------------------
// The tradeable symbols. This mirrors config/symbols.json on the server -- it
// is static configuration, not inferred state. Edit both together if the
// registry changes (there is deliberately no "list symbols" wire message).
const SYMBOLS = ["ALPHA", "BETA", "GAMMA", "DELTA", "EPSILON"];

const HOST = location.hostname || "localhost";
const MARKET_DATA_URL = `ws://${HOST}:9001`;
const ORDER_ENTRY_URL = `ws://${HOST}:9002`;

const MAX_TAPE = 100;      // soft cap on rendered trade history
const MAX_LADDER = 12;     // price levels shown per side

// A per-tab identity. Every order carries a tag derived from it so this tab
// can correlate the gateway's acks/fills back to its own submissions. There is
// no real auth -- own-order identity ultimately comes from the fact that these
// responses arrive on THIS tab's private order-entry connection.
const CLIENT_ID = "c" + Math.random().toString(36).slice(2, 8);
let tagCounter = 0;
const nextTag = () => `${CLIENT_ID}-${tagCounter++}`;

// ---- reconnecting websocket -----------------------------------------------
// Detects onclose, retries with capped backoff, and re-runs an onReady hook on
// every (re)connection so callers can re-subscribe from scratch rather than
// try to resume a pre-disconnect sequence.
class ReconnectingSocket {
  constructor(url, { onMessage, onReady, onStatus }) {
    this.url = url;
    this.onMessage = onMessage;
    this.onReady = onReady;
    this.onStatus = onStatus;
    this.backoff = 500;
    this.ws = null;
    this.connect();
  }

  connect() {
    this.onStatus("connecting");
    const ws = new WebSocket(this.url);
    this.ws = ws;
    ws.onopen = () => {
      this.backoff = 500;
      this.onStatus("up");
      this.onReady();
    };
    ws.onmessage = (ev) => {
      let msg;
      try { msg = JSON.parse(ev.data); } catch { return; }
      this.onMessage(msg);
    };
    ws.onclose = () => {
      this.onStatus("down");
      setTimeout(() => this.connect(), this.backoff);
      this.backoff = Math.min(this.backoff * 2, 5000);
    };
    ws.onerror = () => ws.close();
  }

  send(obj) {
    if (this.ws && this.ws.readyState === WebSocket.OPEN) {
      this.ws.send(JSON.stringify(obj));
      return true;
    }
    return false;
  }
}

// ---- market-data book state ------------------------------------------------
// Mirrors the server's snapshot + sequenced-increment model. Only one symbol
// is subscribed at a time, so a single per-symbol sequence counter is all the
// gap detection needs.
let currentSymbol = SYMBOLS[0];
let book = { symbol: null, bids: new Map(), asks: new Map(), lastSeq: null };
let mdSocket = null;

function resetBook(symbol) {
  book = { symbol, bids: new Map(), asks: new Map(), lastSeq: null };
}

function subscribeCurrent() {
  resetBook(currentSymbol);
  clearTape();
  mdSocket.send({ type: "subscribe", symbol: currentSymbol });
}

function applySnapshot(msg) {
  if (msg.symbol !== currentSymbol) return;
  book.symbol = msg.symbol;
  book.bids = new Map(msg.bids.map(([p, q]) => [p, q]));
  book.asks = new Map(msg.asks.map(([p, q]) => [p, q]));
  book.lastSeq = msg.sequence;
  renderLadder();
}

function applyLiveEvent(msg) {
  if (msg.symbol !== currentSymbol || book.lastSeq === null) return;
  // Every live event (trade OR book_update) advances the same per-symbol
  // sequence. A gap means we missed something -- don't patch around it, just
  // resubscribe for a fresh snapshot. This is the client-side payoff of the
  // per-symbol sequence numbers.
  if (msg.sequence !== book.lastSeq + 1) {
    subscribeCurrent();
    return;
  }
  book.lastSeq = msg.sequence;

  if (msg.type === "trade") {
    addTrade(msg);
  } else if (msg.type === "book_update") {
    const side = msg.side === "bid" ? book.bids : book.asks;
    if (msg.qty === 0) side.delete(msg.price);
    else side.set(msg.price, msg.qty);
    renderLadder();
  }
}

function handleMarketData(msg) {
  switch (msg.type) {
    case "snapshot": applySnapshot(msg); break;
    case "trade":
    case "book_update": applyLiveEvent(msg); break;
    case "error": /* e.g. unknown symbol; ignore for the UI */ break;
  }
}

// ---- depth ladder rendering ------------------------------------------------
const ladderBody = document.getElementById("ladder-body");
const ladderEmpty = document.getElementById("ladder-empty");
const ladderSymbol = document.getElementById("ladder-symbol");

function renderLadder() {
  ladderSymbol.textContent = book.symbol || "";
  const bids = [...book.bids.entries()].sort((a, b) => b[0] - a[0]).slice(0, MAX_LADDER);
  const asks = [...book.asks.entries()].sort((a, b) => a[0] - b[0]).slice(0, MAX_LADDER);

  if (bids.length === 0 && asks.length === 0) {
    ladderBody.innerHTML = "";
    ladderEmpty.style.display = "block";
    ladderEmpty.textContent = book.lastSeq === null ? "Waiting for snapshot…" : "Book is empty.";
    return;
  }
  ladderEmpty.style.display = "none";

  const maxQty = Math.max(1, ...bids.map((r) => r[1]), ...asks.map((r) => r[1]));
  const rows = [];

  // asks: highest price on top, best (lowest) ask just above the spread.
  for (const [price, qty] of [...asks].reverse()) {
    rows.push(askRow(price, qty, maxQty));
  }
  // spread marker
  const bestBid = bids.length ? bids[0][0] : null;
  const bestAsk = asks.length ? asks[0][0] : null;
  const spread = bestBid !== null && bestAsk !== null ? bestAsk - bestBid : null;
  rows.push(`<tr class="spread"><td colspan="3">${spread !== null ? "spread " + spread : "—"}</td></tr>`);
  // bids: best (highest) bid just below the spread.
  for (const [price, qty] of bids) {
    rows.push(bidRow(price, qty, maxQty));
  }
  ladderBody.innerHTML = rows.join("");
}

function askRow(price, qty, maxQty) {
  const mine = myRestingLevels.has(`sell@${price}`) ? " mine" : "";
  const w = (qty / maxQty) * 100;
  return `<tr class="ask${mine}">
    <td class="num"></td>
    <td class="num price">${price}</td>
    <td class="num askcell"><div class="bar" style="width:${w}%"></div><span>${qty}</span></td>
  </tr>`;
}

function bidRow(price, qty, maxQty) {
  const mine = myRestingLevels.has(`buy@${price}`) ? " mine" : "";
  const w = (qty / maxQty) * 100;
  return `<tr class="bid${mine}">
    <td class="num bidcell"><div class="bar" style="width:${w}%"></div><span>${qty}</span></td>
    <td class="num price">${price}</td>
    <td class="num"></td>
  </tr>`;
}

// ---- trade tape ------------------------------------------------------------
const tapeBody = document.getElementById("tape-body");

function clearTape() { tapeBody.innerHTML = ""; }

function addTrade(msg) {
  const tr = document.createElement("tr");
  tr.className = "fresh";
  tr.innerHTML = `<td class="num">${msg.price}</td><td class="num">${msg.qty}</td><td class="muted">${msg.sequence}</td>`;
  tapeBody.prepend(tr);
  while (tapeBody.children.length > MAX_TAPE) tapeBody.lastChild.remove();
}

// ---- my activity (order-entry side) ----------------------------------------
// Every record here is definitionally this tab's own order -- it came back on
// this tab's private order-entry connection. Keyed by client_tag.
const myOrders = new Map();          // tag -> record
const myOrderByServerId = new Map(); // order_id -> record (once acked)
let myRestingLevels = new Set();     // "side@price" for ladder highlighting
const mineList = document.getElementById("mine-list");
let oeSocket = null;

function recomputeRestingLevels() {
  myRestingLevels = new Set();
  for (const rec of myOrders.values()) {
    if (rec.type === "limit" && rec.remaining > 0 && (rec.status === "resting" || rec.status === "partial")) {
      myRestingLevels.add(`${rec.side}@${rec.price}`);
    }
  }
}

function renderMine() {
  const records = [...myOrders.values()].sort((a, b) => b.seq - a.seq).slice(0, 50);
  mineList.innerHTML = records.map((rec) => {
    const cancellable = rec.orderId != null && rec.type === "limit" &&
      rec.remaining > 0 && (rec.status === "resting" || rec.status === "partial");
    const cancelBtn = cancellable
      ? `<button class="cancel" data-tag="${rec.tag}">cancel</button>` : "";
    const priceStr = rec.type === "market" ? "mkt" : rec.price;
    return `<li class="mine-item">
      <span class="tag-side ${rec.side}">${rec.side.toUpperCase()}</span>
      <span>${rec.filled}/${rec.qty} @ ${priceStr}</span>
      <span class="muted">${rec.symbol}</span>
      ${cancelBtn}
      <span class="status ${rec.status}">${rec.status}</span>
    </li>`;
  }).join("");
}

function afterActivityChange() {
  recomputeRestingLevels();
  renderMine();
  renderLadder();
}

function handleOrderEntry(msg) {
  const rec = msg.client_tag != null ? myOrders.get(msg.client_tag)
            : (msg.order_id != null ? myOrderByServerId.get(msg.order_id) : null);

  if (msg.type === "ack") {
    if (rec) {
      rec.orderId = msg.order_id;
      myOrderByServerId.set(msg.order_id, rec);
      if (rec.status === "pending") rec.status = "resting";
    }
  } else if (msg.type === "fill") {
    if (rec) {
      rec.filled += msg.qty;
      rec.remaining = Math.max(0, rec.remaining - msg.qty);
      rec.status = rec.remaining === 0 ? "filled" : "partial";
    }
  } else if (msg.type === "reject") {
    // A tagged reject maps precisely; an untagged engine reject (bad
    // price/qty) is attributed to the most recent still-pending order.
    const target = rec || newestPending();
    if (target) target.status = "rejected";
  }
  afterActivityChange();
}

function newestPending() {
  let best = null;
  for (const r of myOrders.values()) {
    if (r.status === "pending" && (!best || r.seq > best.seq)) best = r;
  }
  return best;
}

// ---- order form ------------------------------------------------------------
const form = document.getElementById("order-form");
const priceInput = document.getElementById("price");
const typeSelect = document.getElementById("order_type");
const submitBtn = document.getElementById("submit-btn");

typeSelect.addEventListener("change", () => {
  priceInput.disabled = typeSelect.value === "market";
});

form.addEventListener("submit", (e) => {
  e.preventDefault();
  const side = document.querySelector('input[name="side"]:checked').value;
  const type = typeSelect.value;
  const price = parseInt(priceInput.value, 10) || 0;
  const qty = parseInt(document.getElementById("qty").value, 10) || 0;
  const tag = nextTag();

  const order = { type: "new_order", symbol: currentSymbol, side, order_type: type, price, qty, client_tag: tag };
  if (!oeSocket.send(order)) return; // not connected; button is already disabled in that state

  myOrders.set(tag, {
    tag, seq: tagCounter, symbol: currentSymbol, side, type,
    price, qty, filled: 0, remaining: qty, orderId: null, status: "pending",
  });
  afterActivityChange();
});

mineList.addEventListener("click", (e) => {
  const btn = e.target.closest("button.cancel");
  if (!btn) return;
  const rec = myOrders.get(btn.dataset.tag);
  if (!rec || rec.orderId == null) return;
  oeSocket.send({ type: "cancel", symbol: rec.symbol, order_id: rec.orderId, client_tag: rec.tag });
  // Cancel produces no order-entry reply (only a market-data book_update), so
  // reflect it optimistically; the ladder will confirm via the feed.
  rec.status = "cancelled";
  rec.remaining = 0;
  afterActivityChange();
});

// ---- connection status pills ----------------------------------------------
function setStatus(id, state) {
  document.getElementById(id).dataset.state = state;
}
function updateSubmitEnabled(state) {
  submitBtn.disabled = state !== "up";
  submitBtn.textContent = state === "up" ? "Send" : "Reconnecting…";
}

// ---- symbol picker ---------------------------------------------------------
const symbolSelect = document.getElementById("symbol");
for (const s of SYMBOLS) {
  const opt = document.createElement("option");
  opt.value = s; opt.textContent = s;
  symbolSelect.appendChild(opt);
}
symbolSelect.value = currentSymbol;
symbolSelect.addEventListener("change", () => {
  const previous = currentSymbol;
  currentSymbol = symbolSelect.value;
  if (mdSocket) {
    mdSocket.send({ type: "unsubscribe", symbol: previous });
    subscribeCurrent();
  }
});

// ---- wire it all up --------------------------------------------------------
mdSocket = new ReconnectingSocket(MARKET_DATA_URL, {
  onMessage: handleMarketData,
  onReady: subscribeCurrent,          // fresh snapshot on every (re)connect
  onStatus: (s) => setStatus("md-status", s),
});

oeSocket = new ReconnectingSocket(ORDER_ENTRY_URL, {
  onMessage: handleOrderEntry,
  onReady: () => {},
  onStatus: (s) => { setStatus("oe-status", s); updateSubmitEnabled(s); },
});

updateSubmitEnabled("connecting");
