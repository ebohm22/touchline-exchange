"use strict";

// EPL Exchange — the Phase 13 human play UI. A pure consumer of two server
// surfaces (D38 preserved: no matching, pricing, or money math here):
//   1. The play API (same-origin HTTP): auth, portfolio/phase state,
//      order submission, and the gameweek advance control.
//   2. The public market-data WebSocket: live book + tape for the selected
//      club, replaying the server's snapshot+increment protocol.

// ---- session ---------------------------------------------------------------
const STORAGE_KEY = "epl-play-session";
let session = null; // { token, account_id, username }
try { session = JSON.parse(localStorage.getItem(STORAGE_KEY)); } catch { session = null; }

function saveSession(s) {
  session = s;
  if (s) localStorage.setItem(STORAGE_KEY, JSON.stringify(s));
  else localStorage.removeItem(STORAGE_KEY);
}

// ---- api -------------------------------------------------------------------
async function api(path, { method = "GET", body = null } = {}) {
  const headers = {};
  if (session && session.token) headers["Authorization"] = `Bearer ${session.token}`;
  if (body !== null) headers["Content-Type"] = "application/json";
  const res = await fetch(path, {
    method,
    headers,
    body: body === null ? undefined : JSON.stringify(body),
  });
  let json = {};
  try { json = await res.json(); } catch { json = {}; }
  return { status: res.status, body: json };
}

// ---- money formatting --------------------------------------------------------
const fmtGBP = (cents) => "£" + (cents / 100).toLocaleString("en-GB", {
  minimumFractionDigits: 2, maximumFractionDigits: 2,
});
const parsePriceCents = (text) => {
  const value = Number.parseFloat(text);
  if (!Number.isFinite(value) || value <= 0) return null;
  return Math.round(value * 100);
};

// ---- elements ---------------------------------------------------------------
const el = (id) => document.getElementById(id);
const authView = el("auth-view");
const playView = el("play-view");

// ---- auth flow ---------------------------------------------------------------
el("register-form").addEventListener("submit", async (ev) => {
  ev.preventDefault();
  const { status, body } = await api("/api/register", {
    method: "POST",
    body: { username: el("reg-username").value.trim(), password: el("reg-password").value },
  });
  if (status === 200) {
    saveSession({ token: body.token, account_id: body.account_id, username: body.username });
    el("auth-error").textContent = "";
    refreshNow();
  } else {
    el("auth-error").textContent = `registration failed: ${body.error || status}`;
  }
});

el("login-form").addEventListener("submit", async (ev) => {
  ev.preventDefault();
  const { status, body } = await api("/api/login", {
    method: "POST",
    body: { username: el("login-username").value.trim(), password: el("login-password").value },
  });
  if (status === 200) {
    saveSession({ token: body.token, account_id: body.account_id, username: body.username });
    el("auth-error").textContent = "";
    refreshNow();
  } else {
    el("auth-error").textContent = `login failed: ${body.error || status}`;
  }
});

el("logout-btn").addEventListener("click", () => {
  saveSession(null);
  location.reload();
});

// ---- state polling -----------------------------------------------------------
// The portfolio/phase view refreshes on a modest poll (the deliberate v1
// choice for local play); the live book and tape stay push-driven over the
// market-data WebSocket below.
let state = null;
let pollTimer = null;

async function refreshNow() {
  if (!session) { render(); return; }
  const { status, body } = await api("/api/state");
  if (status === 401) { saveSession(null); render(); return; }
  if (status === 200) {
    state = body;
    recordPrices();
    ensureMarketData();
    render();
  }
}

function startPolling() {
  if (pollTimer) clearInterval(pollTimer);
  pollTimer = setInterval(refreshNow, 1000);
  refreshNow();
}

// ---- market data (public WS feed) ---------------------------------------------
const WILDCARD_HOSTS = new Set(["", "0.0.0.0", "::", "[::]"]);
const HOST = WILDCARD_HOSTS.has(location.hostname) ? "localhost" : location.hostname;

let symbols = [];
let currentSymbol = null;
let md = { ws: null, port: null, backoff: 500 };
let book = { bids: new Map(), asks: new Map(), lastSeq: null };
let tape = [];

// Per-club price history for the chart, accumulated from each state poll (the
// server sends last price per symbol). Bounded so it stays a rolling window.
const priceHistory = {};
const MAX_HISTORY = 150;
let priceChart = null;

function recordPrices() {
  if (!state || !state.prices) return;
  for (const [sym, px] of Object.entries(state.prices)) {
    (priceHistory[sym] || (priceHistory[sym] = [])).push(px);
    if (priceHistory[sym].length > MAX_HISTORY) priceHistory[sym].shift();
  }
}

function ensureMarketData() {
  if (!state || !state.market_data_port) return;
  symbols = Object.keys(state.prices || {}).sort();
  if (!currentSymbol && symbols.length > 0) currentSymbol = symbols[0];
  if (md.ws === null || md.port !== state.market_data_port) {
    md.port = state.market_data_port;
    connectMarketData();
  }
}

function connectMarketData() {
  if (md.ws) { try { md.ws.onclose = null; md.ws.close(); } catch { /* already gone */ } }
  const ws = new WebSocket(`ws://${HOST}:${md.port}`);
  md.ws = ws;
  ws.onopen = () => { md.backoff = 500; subscribeCurrent(); };
  ws.onmessage = (ev) => {
    let msg;
    try { msg = JSON.parse(ev.data); } catch { return; }
    handleMarketData(msg);
  };
  ws.onclose = () => {
    setTimeout(() => { if (md.port) connectMarketData(); }, md.backoff);
    md.backoff = Math.min(md.backoff * 2, 5000);
  };
  ws.onerror = () => ws.close();
}

function subscribeCurrent() {
  if (!currentSymbol || !md.ws || md.ws.readyState !== WebSocket.OPEN) return;
  book = { bids: new Map(), asks: new Map(), lastSeq: null };
  tape = [];
  md.ws.send(JSON.stringify({ type: "subscribe", symbol: currentSymbol }));
}

function handleMarketData(msg) {
  if (msg.symbol !== currentSymbol) return;
  if (msg.type === "snapshot") {
    book.bids = new Map(msg.bids.map(([p, q]) => [p, q]));
    book.asks = new Map(msg.asks.map(([p, q]) => [p, q]));
    book.lastSeq = msg.sequence;
    renderBook();
    return;
  }
  if (book.lastSeq === null) return;
  if (msg.sequence !== book.lastSeq + 1) { subscribeCurrent(); return; } // gap: resnapshot
  book.lastSeq = msg.sequence;
  if (msg.type === "trade") {
    tape.unshift(msg);
    tape = tape.slice(0, 40);
    renderTape();
  } else if (msg.type === "book_update") {
    const side = msg.side === "bid" ? book.bids : book.asks;
    if (msg.qty === 0) side.delete(msg.price);
    else side.set(msg.price, msg.qty);
    renderBook();
  }
}

function selectSymbol(symbol) {
  currentSymbol = symbol;
  subscribeCurrent();
  autofillPrice();
  render();
}

// Fill the price field with the best quote to trade against: the ask when
// buying, the bid when selling. Explicit user actions only (select / side
// toggle / empty field) so it never clobbers a price being typed.
function autofillPrice() {
  if (!state || !state.book || !currentSymbol) return;
  const top = state.book[currentSymbol];
  if (!top) return;
  const side = document.getElementById("order-side").value;
  const cents = side === "buy" ? top.ask : top.bid;
  if (cents > 0) document.getElementById("order-price").value = (cents / 100).toFixed(2);
}

// ---- actions -------------------------------------------------------------------
el("order-form").addEventListener("submit", async (ev) => {
  ev.preventDefault();
  const price = parsePriceCents(el("order-price").value);
  const qty = Number.parseInt(el("order-qty").value, 10);
  const statusLine = el("order-status");
  if (!currentSymbol || price === null || !Number.isFinite(qty) || qty <= 0) {
    statusLine.textContent = "enter a valid price and quantity";
    return;
  }
  statusLine.textContent = "placing…";
  const { status, body } = await api("/api/order", {
    method: "POST",
    body: { symbol: currentSymbol, side: el("order-side").value, price, qty },
  });
  if (status !== 200) {
    statusLine.textContent = `not placed: ${body.error || status}`;
  } else if (!body.accepted) {
    statusLine.textContent = `rejected: ${body.reason}`;
  } else if (body.filled > 0) {
    statusLine.textContent =
      `filled ${body.filled} @ ~${fmtGBP(body.avg_price)}` +
      (body.rested > 0 ? `, ${body.rested} resting` : "");
  } else {
    statusLine.textContent = `resting ${body.rested} (order #${body.order_id})`;
  }
  refreshNow();
});

async function cancelOrder(orderId) {
  const { status, body } = await api("/api/cancel", { method: "POST", body: { order_id: orderId } });
  el("order-status").textContent =
    status === 200 && body.cancelled ? `cancelled #${orderId}`
                                     : `cancel failed: ${body.reason || body.error || status}`;
  refreshNow();
}

el("advance-btn").addEventListener("click", async () => {
  const btn = el("advance-btn");
  const statusLine = el("advance-status");
  btn.disabled = true;
  statusLine.textContent = state && state.phase === "trading_window"
      ? "resolving gameweek — locking dividends, playing matches, paying out…"
      : "starting season…";
  const { status, body } = await api("/api/advance", { method: "POST" });
  btn.disabled = false;
  statusLine.textContent = status === 200 ? "" : `advance failed: ${body.error || status}`;
  refreshNow();
});

// ---- rendering -------------------------------------------------------------------
function render() {
  const authed = session !== null;
  authView.classList.toggle("hidden", authed);
  playView.classList.toggle("hidden", !authed);
  el("logout-btn").classList.toggle("hidden", !authed);
  el("whoami").textContent = authed ? session.username : "";
  if (!authed || !state) {
    el("phase-badge").textContent = authed ? "connecting…" : "signed out";
    el("phase-badge").className = "badge";
    return;
  }

  const phase = state.phase;
  const badge = el("phase-badge");
  const labels = {
    pre_season: ["pre-season", "waiting"],
    trading_window: [`trading — gameweek ${state.gameweek}`, "trading"],
    resolving: ["resolving…", "waiting"],
    season_complete: ["season complete", "done"],
    failed: ["season failed", "failed"],
  };
  const [text, cls] = labels[phase] || [phase, ""];
  badge.textContent = text;
  badge.className = `badge ${cls}`;
  el("gameweek-label").textContent =
    state.total_gameweeks ? `gw ${state.gameweek}/${state.total_gameweeks}` : "";

  const advance = el("advance-btn");
  if (phase === "pre_season") {
    advance.textContent = "Start season";
    advance.disabled = false;
  } else if (phase === "trading_window") {
    advance.textContent = `Play gameweek ${state.gameweek}`;
    advance.disabled = false;
  } else {
    advance.textContent = phase === "season_complete" ? "Season complete" : "…";
    advance.disabled = true;
  }

  renderMarket();
  renderPortfolio();
  renderLeaderboard();
  renderResult();
  renderBook();
  renderChart();
  if (!el("order-price").value) autofillPrice();
}

function renderMarket() {
  const body = el("market-body");
  body.innerHTML = "";
  for (const symbol of symbols) {
    const tr = document.createElement("tr");
    if (symbol === currentSymbol) tr.className = "selected";
    const price = state.prices[symbol];
    tr.innerHTML = `<td>${symbol}</td><td class="num">${fmtGBP(price)}</td>`;
    tr.onclick = () => selectSymbol(symbol);
    body.appendChild(tr);
  }
  const fixtures = el("fixtures-list");
  fixtures.innerHTML = "";
  for (const f of state.fixtures || []) {
    const li = document.createElement("li");
    li.textContent = `${f.home} v ${f.away}`;
    fixtures.appendChild(li);
  }
  el("selected-symbol").textContent = currentSymbol || "—";
}

function renderBook() {
  const bids = [...book.bids.entries()].sort((a, b) => b[0] - a[0]).slice(0, 10);
  const asks = [...book.asks.entries()].sort((a, b) => a[0] - b[0]).slice(0, 10);
  el("bids-body").innerHTML =
    bids.map(([p, q]) => `<tr><td class="num">${q}</td><td class="num bid">${fmtGBP(p)}</td></tr>`).join("");
  el("asks-body").innerHTML =
    asks.map(([p, q]) => `<tr><td class="num ask">${fmtGBP(p)}</td><td class="num">${q}</td></tr>`).join("");
}

function renderTape() {
  el("tape-list").innerHTML = tape
    .map((t) => `<li>${t.qty} @ <span class="px">${fmtGBP(t.price)}</span></li>`)
    .join("");
}

function renderPortfolio() {
  const pf = state.portfolio;
  if (!pf) return;
  el("pf-cash").textContent = fmtGBP(pf.cash);
  el("pf-holdings").textContent = fmtGBP(pf.holdings_value);
  el("pf-networth").textContent = fmtGBP(pf.net_worth);
  el("positions-body").innerHTML = (pf.positions || [])
    .map(renderPositionRow)
    .join("");
  const orders = el("orders-body");
  orders.innerHTML = "";
  for (const o of pf.open_orders || []) {
    const tr = document.createElement("tr");
    tr.innerHTML = `<td>${o.symbol}</td><td>${o.side}</td>` +
                   `<td class="num">${fmtGBP(o.price)}</td><td class="num">${o.remaining}</td>`;
    const td = document.createElement("td");
    const btn = document.createElement("button");
    btn.className = "ghost";
    btn.textContent = "✕";
    btn.onclick = () => cancelOrder(o.order_id);
    td.appendChild(btn);
    tr.appendChild(td);
    orders.appendChild(tr);
  }
}

// One holdings row: quantity (negative = short), average entry ("Bought"), the
// price it can be closed at now ("Now" = bid for a long, ask to buy a short
// back), and the percentage move in the position's favour.
function renderPositionRow(p) {
  const short = p.qty < 0;
  const qtyCell = short ? `<span class="short">${p.qty} short</span>` : `${p.qty}`;
  const avg = p.avg_cost || 0;
  const now = p.close_price || p.last_price || 0;
  let pct = "—", pctClass = "";
  if (avg > 0 && now > 0) {
    // A long gains when price rises; a short gains when price falls.
    const move = short ? (avg - now) / avg : (now - avg) / avg;
    const val = (move * 100);
    pct = (val >= 0 ? "+" : "") + val.toFixed(1) + "%";
    pctClass = val >= 0 ? "gain" : "loss";
  }
  return `<tr>
    <td>${p.symbol}</td>
    <td class="num">${qtyCell}</td>
    <td class="num">${avg ? fmtGBP(avg) : "—"}</td>
    <td class="num">${now ? fmtGBP(now) : "—"}</td>
    <td class="num ${pctClass}">${pct}</td>
    <td class="num">${fmtGBP(p.value)}</td>
  </tr>`;
}

// Per-club price chart (Chart.js), driven by the rolling history the state
// poll accumulates -- the play-side cousin of the observer's club chart.
function renderChart() {
  if (!window.Chart || !currentSymbol) return;
  const canvas = document.getElementById("price-chart");
  if (!canvas) return;
  const series = priceHistory[currentSymbol] || [];
  const labels = series.map((_, i) => i);
  const data = series.map((c) => c / 100);
  if (priceChart) {
    priceChart.data.labels = labels;
    priceChart.data.datasets[0].data = data;
    priceChart.update("none");
    return;
  }
  priceChart = new Chart(canvas, {
    type: "line",
    data: { labels, datasets: [{ data, borderColor: "#4ea1ff", borderWidth: 1.5,
                                 pointRadius: 0, fill: false, tension: 0 }] },
    options: {
      responsive: true, maintainAspectRatio: false, animation: false, events: [],
      plugins: { legend: { display: false }, tooltip: { enabled: false } },
      scales: { x: { display: false },
                y: { ticks: { color: "#8a93a3", font: { size: 10 },
                              callback: (v) => "£" + v.toFixed(2) },
                     grid: { color: "#2a3140" } } },
    },
  });
}

function renderLeaderboard() {
  el("leaderboard-list").innerHTML = (state.leaderboard || [])
    .map((row) => `<li class="${row.you ? "you" : ""}">${row.name} — ${fmtGBP(row.net_worth)}</li>`)
    .join("");
}

function renderResult() {
  const view = el("result-view");
  const resolve = state.last_resolve;
  if (!resolve || resolve.gameweek === undefined) { view.classList.add("hidden"); return; }
  view.classList.remove("hidden");
  el("result-title").textContent = `Gameweek ${resolve.gameweek} results`;
  el("result-list").innerHTML = (resolve.results || [])
    .map((r) => `<li>${r.home} ${r.home_goals} – ${r.away_goals} ${r.away}</li>`)
    .join("");
  const dividend = state.last_dividend || 0;
  el("result-dividend").textContent =
    dividend > 0 ? `You received ${fmtGBP(dividend)} in dividends.`
                 : "No dividends this gameweek.";
}

// ---- boot ------------------------------------------------------------------------
el("order-side").addEventListener("change", autofillPrice);
startPolling();
render();
