"use strict";
// Season Observer dashboard.
//
// One central piece of state drives everything (plan 2.5 / 3.4): the loaded
// event log (`state.events`) and the current sequence number (`state.cursor`).
// Every panel is an independent render function that projects the log up to
// the cursor -- a pure function, the same computation whether the cursor is
// pinned to "latest" (live) or parked at gameweek 12 (replay). There is no
// separate replay code path.
//
// READ-ONLY BY HARD RULE (plan 3.5): this page never sends a WebSocket
// message and has no order-entry code path at all. The one `WebSocket` here
// only ever receives; the server closes anyone who transmits.

/* ---------- formatting helpers -------------------------------------------- */

const fmtInt = (n) => Number(n).toLocaleString("en-US");
const fmtMoney = (cents) => {
  const sign = cents < 0 ? "-" : "";
  const abs = Math.abs(Number(cents));
  return `${sign}$${fmtInt(Math.floor(abs / 100))}.${String(abs % 100).padStart(2, "0")}`;
};
const fmtDelta = (cents) => (cents >= 0 ? "+" : "") + fmtMoney(cents);
const fmtDate = (ts) => new Date(ts * 1000).toISOString().slice(0, 10);
const el = (id) => document.getElementById(id);

// Mirrors config/dividends.json + custody::dividend_per_share (D62: the
// dashboard replays the tested C++ money rules). Cumulative on-pitch
// "performance" == Σ of this over a club's results, the same input the C++
// market-balance metric uses for the performance-vs-price scatter.
const DIVIDEND_FORMULA = { win: 50, draw: 20, loss: 0, goal: 5, clean: 10 };
function dividendPerShare(goalsFor, goalsAgainst) {
  let dps = goalsFor > goalsAgainst ? DIVIDEND_FORMULA.win
          : goalsFor === goalsAgainst ? DIVIDEND_FORMULA.draw : DIVIDEND_FORMULA.loss;
  dps += DIVIDEND_FORMULA.goal * goalsFor;
  if (goalsAgainst === 0) dps += DIVIDEND_FORMULA.clean;
  return dps < 0 ? 0 : dps;
}

/* ---------- central state -------------------------------------------------- */

const state = {
  events: [],        // SeasonEvent objects; events[i].seq === i + 1
  cursor: 0,         // the ONE shared scrub value: project events[0..cursor)
  follow: true,      // true == cursor stays pinned to the newest event
  connected: false,  // live WS currently open
  selectedClub: "",
  selectedBot: "",
  selectedGw: 0,     // 0 == latest at cursor
  tapeSymbol: "",
  tapeAccount: "",
};

let dirty = false;
const markDirty = () => { dirty = true; };

// Throttled render loop (plan 1.3 / 4.2): a fast-forwarded season can emit
// thousands of events per second; the visible frame rate is a setting, not a
// function of event arrival rate.
setInterval(() => {
  if (!dirty) return;
  dirty = false;
  render();
}, 100);

function ingest(rawEvents) {
  for (const event of rawEvents) {
    if (event.seq !== state.events.length + 1) {
      console.warn("observer: dropped out-of-sequence event", event.seq,
                    "expected", state.events.length + 1);
      continue;
    }
    state.events.push(event);
  }
  if (state.follow) state.cursor = state.events.length;
  markDirty();
}

function resetData() {
  state.events = [];
  state.cursor = 0;
  state.follow = true;
  state.selectedGw = 0;
  markDirty();
}

/* ---------- the projection -------------------------------------------------
   One O(N) pass over events[0..upTo), mirroring the exchange's own money
   rules exactly (and the tested C++ projections in observer_core): cash moves
   by integer notional, holdings by shares, valuation at last trade price
   seeded from each listing's opening price. Everything every panel needs
   comes out of this single pass. */

function project(upTo) {
  const accounts = new Map();   // id -> {name,isHouse,cash,startingCash,dividends,tradeCount}
  const holdings = new Map();   // id -> Map(symbol -> qty)
  const listings = new Map();   // symbol -> {name,issued,open}
  const listingOrder = [];
  const lastPrice = new Map();  // symbol -> price
  const priceSeries = new Map();// symbol -> [price...]
  const trades = [];
  const results = [];           // {gw,home,away,hs,as,ts}
  const dividends = [];
  const dps = new Map();        // gw -> Map(symbol -> per_share)
  const boundaries = [];        // {gw,seq,ts}
  const netWorthSeries = new Map(); // id -> [{label,value}]
  const relegated = new Set();
  const performance = new Map();     // symbol -> cumulative on-pitch performance score
  const poolSeries = [];             // {gw,value}: dividend pool at each boundary
  let pool = 0;                      // Phase 11 dividend pool (fees/diversion in, dividends out)
  let houseId = null;

  const acct = (id) => accounts.get(id);
  const hold = (id, symbol, delta) => {
    if (!holdings.has(id)) holdings.set(id, new Map());
    const bySym = holdings.get(id);
    const next = (bySym.get(symbol) || 0) + delta;
    if (next === 0) bySym.delete(symbol); else bySym.set(symbol, next);
  };
  const netWorth = (id) => {
    let value = acct(id).cash;
    for (const [symbol, qty] of holdings.get(id) || []) {
      value += (lastPrice.get(symbol) || 0) * qty;
    }
    return value;
  };

  for (let i = 0; i < upTo; i++) {
    const e = state.events[i];
    switch (e.type) {
      case "account_created":
        accounts.set(e.account_id, {
          name: e.name, isHouse: !!e.house, cash: e.starting_cash,
          startingCash: e.starting_cash, dividends: 0, tradeCount: 0,
        });
        if (e.house) houseId = e.account_id;
        break;
      case "listing":
        listings.set(e.symbol, { name: e.club_name, issued: e.issued, open: e.open_price });
        listingOrder.push(e.symbol);
        lastPrice.set(e.symbol, e.open_price);
        priceSeries.set(e.symbol, [e.open_price]);
        if (houseId !== null) hold(houseId, e.symbol, e.issued);
        break;
      case "trade": {
        const notional = e.price * e.qty;
        // Phase 11: each side pays the per-side fee; the house's IPO sale
        // additionally diverts to the pool. Absent (undefined -> 0) on a
        // pre-Phase-11 recording, so those replay exactly as before -- and this
        // mirrors the tested C++ projection / real ledger to the cent.
        const fee = e.fee || 0;
        const diversion = e.pool_diversion || 0;
        acct(e.buyer).cash -= notional + fee;
        hold(e.buyer, e.symbol, e.qty);
        acct(e.seller).cash += notional - fee - diversion;
        hold(e.seller, e.symbol, -e.qty);
        pool += 2 * fee + diversion;
        acct(e.buyer).tradeCount += 1;
        if (e.seller !== e.buyer) acct(e.seller).tradeCount += 1;
        lastPrice.set(e.symbol, e.price);
        priceSeries.get(e.symbol).push(e.price);
        trades.push(e);
        break;
      }
      case "dividend": {
        acct(e.account_id).cash += e.amount;
        acct(e.account_id).dividends += e.amount;
        pool -= e.amount;  // longs draw from the pool; short pay-in-lieu (amount<0) tops it up
        dividends.push(e);
        if (!dps.has(e.gw)) dps.set(e.gw, new Map());
        dps.get(e.gw).set(e.symbol, e.per_share);
        break;
      }
      case "match_result":
        results.push({ gw: e.gw, home: e.home, away: e.away, hs: e.home_goals, as: e.away_goals, ts: e.ts });
        performance.set(e.home, (performance.get(e.home) || 0) + dividendPerShare(e.home_goals, e.away_goals));
        performance.set(e.away, (performance.get(e.away) || 0) + dividendPerShare(e.away_goals, e.home_goals));
        break;
      case "gameweek_boundary": {
        boundaries.push({ gw: e.gw, seq: e.seq, ts: e.ts });
        // The boundary snapshot is authoritative when present (economy on);
        // otherwise fall back to the tracked running balance (0 when off).
        poolSeries.push({ gw: e.gw, value: e.pool_balance !== undefined ? e.pool_balance : pool });
        for (const [id] of accounts) {
          if (!netWorthSeries.has(id)) netWorthSeries.set(id, []);
          netWorthSeries.get(id).push({ label: "GW" + e.gw, value: netWorth(id) });
        }
        break;
      }
      case "relegation": {
        acct(e.account_id).cash += e.amount;
        hold(e.account_id, e.symbol, -e.shares);
        relegated.add(e.symbol);
        break;
      }
      default:
        break;
    }
  }

  // Leaderboard: house excluded, net worth desc, name asc on ties -- the same
  // ordering rule the tested C++ projection uses.
  const leaderboard = [];
  for (const [id, account] of accounts) {
    if (account.isHouse) continue;
    let holdingsValue = 0;
    for (const [symbol, qty] of holdings.get(id) || []) {
      holdingsValue += (lastPrice.get(symbol) || 0) * qty;
    }
    leaderboard.push({
      id, name: account.name, cash: account.cash, holdingsValue,
      netWorth: account.cash + holdingsValue,
      delta: account.cash + holdingsValue - account.startingCash,
    });
  }
  leaderboard.sort((a, b) =>
    b.netWorth - a.netWorth || a.name.localeCompare(b.name) || a.id - b.id);

  return { accounts, holdings, listings, listingOrder, lastPrice, priceSeries, trades,
           results, dividends, dps, boundaries, netWorthSeries, relegated, houseId, leaderboard,
           performance, poolSeries, pool };
}

// Boundaries over the WHOLE log (not just up to the cursor): the scrub bar
// must let you jump forward from a parked position.
function allBoundaries() {
  const markers = [];
  for (const e of state.events) {
    if (e.type === "gameweek_boundary") markers.push({ gw: e.gw, seq: e.seq });
  }
  return markers;
}

/* ---------- chart registry -------------------------------------------------
   Chart.js instances are heavyweight; keep one per canvas and swap its data
   in place on every render (animation off) instead of recreating. */

const charts = new Map();

function upsertLineChart(canvas, key, labels, data, opts = {}) {
  const existing = charts.get(key);
  if (existing) {
    existing.data.labels = labels;
    existing.data.datasets[0].data = data;
    existing.update("none");
    return existing;
  }
  const chart = new Chart(canvas, {
    type: "line",
    data: {
      labels,
      datasets: [{
        data,
        borderColor: opts.color || "#388bfd",
        borderWidth: opts.width || 1.5,
        pointRadius: 0,
        fill: false,
        tension: 0,
      }],
    },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      animation: false,
      events: [],  // spectator charts: no hover machinery needed
      plugins: { legend: { display: false }, tooltip: { enabled: false } },
      scales: opts.axes
        ? { x: { display: false },
            y: { ticks: { color: "#8b949e", font: { size: 10 },
                          callback: (v) => fmtMoney(v) },
                 grid: { color: "#21262d" } } }
        : { x: { display: false }, y: { display: false } },
    },
  });
  charts.set(key, chart);
  return chart;
}

function upsertScatterChart(canvas, key, points) {
  const data = points.map((p) => ({ x: p.x, y: p.y }));
  const labels = points.map((p) => p.symbol);
  const existing = charts.get(key);
  if (existing) {
    existing.data.datasets[0].data = data;
    existing.data.datasets[0].pointLabels = labels;
    existing.update("none");
    return existing;
  }
  const chart = new Chart(canvas, {
    type: "scatter",
    data: { datasets: [{ data, pointLabels: labels, backgroundColor: "#2ea043",
                         pointRadius: 4, pointHoverRadius: 6 }] },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      animation: false,
      // Unlike the sparkline/detail charts, this one's whole point is to let
      // you identify which club a dot is -- so hover events (not click/drag)
      // stay enabled here, the one exception to the spectator-charts-don't-
      // need-interaction rule.
      events: ["mousemove", "mouseout"],
      plugins: {
        legend: { display: false },
        tooltip: {
          enabled: true,
          callbacks: {
            title: (items) => items[0].dataset.pointLabels[items[0].dataIndex],
            label: (item) =>
              `performance ${item.parsed.x.toFixed(0)} · return ${item.parsed.y >= 0 ? "+" : ""}${item.parsed.y.toFixed(1)}%`,
          },
        },
      },
      scales: {
        x: { title: { display: true, text: "performance", color: "#8b949e", font: { size: 10 } },
             ticks: { color: "#8b949e", font: { size: 10 } }, grid: { color: "#21262d" } },
        y: { title: { display: true, text: "price return %", color: "#8b949e", font: { size: 10 } },
             ticks: { color: "#8b949e", font: { size: 10 }, callback: (v) => v + "%" },
             grid: { color: "#21262d" } },
      },
    },
  });
  charts.set(key, chart);
  return chart;
}

function downsample(series, maxPoints) {
  if (series.length <= maxPoints) return series;
  const step = series.length / maxPoints;
  const out = [];
  for (let i = 0; i < maxPoints - 1; i++) out.push(series[Math.floor(i * step)]);
  out.push(series[series.length - 1]);
  return out;
}

/* ---------- render functions ------------------------------------------------ */

function render() {
  const view = project(state.cursor);
  renderScrub(view);
  renderLeaderboard(view);
  renderMarket(view);
  renderTape(view);
  renderClub(view);
  renderBot(view);
  renderPool(view);
  renderScatter(view);
  renderGameweek(view);
}

function renderPool(view) {
  const headline = el("pool-headline");
  if (view.poolSeries.length === 0) {
    headline.textContent = "no closed economy in this recording";
    upsertLineChart(el("pool-chart"), "pool", [], []);
    return;
  }
  let lo = view.poolSeries[0].value, hi = view.poolSeries[0].value;
  for (const p of view.poolSeries) { lo = Math.min(lo, p.value); hi = Math.max(hi, p.value); }
  headline.textContent = `${fmtMoney(view.pool)} now · band [${fmtMoney(lo)}, ${fmtMoney(hi)}]`;
  upsertLineChart(el("pool-chart"), "pool", view.poolSeries.map((p) => "GW" + p.gw),
                  view.poolSeries.map((p) => p.value), { axes: true, color: "#8957e5", width: 1.5 });
}

function renderScatter(view) {
  // One point per club: cumulative on-pitch performance (x) vs. price return
  // since IPO (y). A positive slope means the market is pricing merit.
  const points = [];
  for (const symbol of view.listingOrder) {
    const listing = view.listings.get(symbol);
    if (!listing || !listing.open) continue;
    const last = view.lastPrice.get(symbol) || 0;
    points.push({
      x: view.performance.get(symbol) || 0,
      y: ((last - listing.open) / listing.open) * 100,
      symbol,
    });
  }
  const headline = el("scatter-headline");
  headline.textContent = points.length > 0 ? `${points.length} clubs` : "no clubs yet";
  upsertScatterChart(el("scatter-chart"), "scatter", points);
}

function renderScrub(view) {
  const scrub = el("scrub");
  scrub.max = state.events.length;
  scrub.value = state.cursor;
  el("live-btn").dataset.live = state.follow && state.connected ? "on" : "off";
  el("event-count").textContent = `${fmtInt(state.events.length)} events`;

  const label = el("scrub-label");
  if (state.cursor === 0) {
    label.textContent = state.events.length > 0 ? "at season start" : "no season loaded";
  } else {
    const at = state.events[state.cursor - 1];
    const settled = view.boundaries.length > 0 ? view.boundaries[view.boundaries.length - 1].gw : 0;
    label.textContent =
      `seq ${fmtInt(state.cursor)} / ${fmtInt(state.events.length)}` +
      ` · ${fmtDate(at.ts)}` + (settled > 0 ? ` · GW${settled} settled` : " · pre-season");
  }

  const jump = el("gw-jump");
  const markers = allBoundaries();
  const settledAtCursor = view.boundaries.length;
  let html = state.events.length > 0 ? `<button data-seq="0">start</button>` : "";
  for (let i = 0; i < markers.length; i++) {
    const at = state.cursor >= markers[i].seq &&
               (i + 1 >= markers.length || state.cursor < markers[i + 1].seq);
    html += `<button data-seq="${markers[i].seq}" class="${at ? "at" : ""}">GW${markers[i].gw}</button>`;
  }
  if (jump.dataset.rendered !== html) {  // avoid re-creating identical buttons
    jump.innerHTML = html;
    jump.dataset.rendered = html;
    for (const button of jump.querySelectorAll("button")) {
      button.addEventListener("click", () => {
        pauseAt(Number(button.dataset.seq));
      });
    }
  }
  void settledAtCursor;
}

function renderLeaderboard(view) {
  const body = el("leaderboard-body");
  el("leaderboard-empty").hidden = view.leaderboard.length > 0;
  const rows = view.leaderboard.map((row, i) => {
    const cls = row.delta > 0 ? "up" : row.delta < 0 ? "down" : "";
    return `<tr data-bot="${row.id}"><td class="rank">${i + 1}</td><td>${row.name}</td>` +
           `<td class="num">${fmtMoney(row.cash)}</td>` +
           `<td class="num">${fmtMoney(row.holdingsValue)}</td>` +
           `<td class="num">${fmtMoney(row.netWorth)}</td>` +
           `<td class="num ${cls}">${fmtDelta(row.delta)}</td></tr>`;
  }).join("");
  body.innerHTML = rows;
  for (const tr of body.querySelectorAll("tr")) {
    tr.addEventListener("click", () => {
      state.selectedBot = tr.dataset.bot;
      markDirty();
    });
  }
}

function renderMarket(view) {
  const grid = el("sparkline-grid");
  // Create cards once per symbol set; update contents in place.
  const want = view.listingOrder.join(",");
  if (grid.dataset.symbols !== want) {
    grid.dataset.symbols = want;
    charts.forEach((chart, key) => {
      if (key.startsWith("spark:")) { chart.destroy(); charts.delete(key); }
    });
    grid.innerHTML = view.listingOrder.map((symbol) =>
      `<div class="spark-card" data-symbol="${symbol}">` +
      `<div class="spark-head"><span class="spark-sym">${symbol}</span>` +
      `<span class="spark-px"></span></div>` +
      `<span class="spark-delta"></span><div class="spark-box"><canvas></canvas></div></div>`).join("");
    for (const card of grid.querySelectorAll(".spark-card")) {
      card.addEventListener("click", () => {
        state.selectedClub = card.dataset.symbol;
        markDirty();
      });
    }
  }
  for (const card of grid.querySelectorAll(".spark-card")) {
    const symbol = card.dataset.symbol;
    const series = view.priceSeries.get(symbol) || [];
    const last = view.lastPrice.get(symbol) || 0;
    const open = (view.listings.get(symbol) || { open: 0 }).open;
    const delta = open > 0 ? ((last - open) / open) * 100 : 0;
    const relegated = view.relegated.has(symbol);
    card.querySelector(".spark-px").textContent = fmtMoney(last);
    const deltaEl = card.querySelector(".spark-delta");
    // Always show the season's actual price move -- that IS the club's
    // performance signal, relegated or not. A relegated club just stops
    // trading at its cash-out price, so its delta is its final verdict; a
    // small muted tag notes relegation without hiding the number.
    const pct = `${delta >= 0 ? "+" : ""}${delta.toFixed(1)}%`;
    deltaEl.innerHTML = relegated ? `${pct} <span class="muted">(relegated)</span>` : pct;
    deltaEl.style.color = delta >= 0 ? "var(--up)" : "var(--down)";
    const data = downsample(series, 60);
    upsertLineChart(card.querySelector("canvas"), "spark:" + symbol,
                    data.map((_, i) => i), data,
                    { color: delta >= 0 ? "#2ea043" : "#f85149", width: 1 });
  }
}

function renderTape(view) {
  const symbolFilter = el("tape-symbol");
  const accountFilter = el("tape-account");
  populateSelect(symbolFilter, view.listingOrder.map((s) => [s, s]), "all clubs", state.tapeSymbol);
  populateSelect(accountFilter,
                 [...view.accounts].map(([id, a]) => [String(id), a.name]),
                 "all accounts", state.tapeAccount);

  const matches = [];
  for (let i = view.trades.length - 1; i >= 0 && matches.length < 20; i--) {
    const t = view.trades[i];
    if (state.tapeSymbol && t.symbol !== state.tapeSymbol) continue;
    if (state.tapeAccount) {
      const id = Number(state.tapeAccount);
      if (t.buyer !== id && t.seller !== id) continue;
    }
    matches.push(t);
  }
  const name = (id) => (view.accounts.get(id) || { name: "?" }).name;
  el("tape-body").innerHTML = matches.map((t) =>
    `<tr class="${t.taker_side}"><td>${t.gw}</td><td>${t.symbol}</td>` +
    `<td class="num px">${fmtMoney(t.price)}</td><td class="num">${fmtInt(t.qty)}</td>` +
    `<td>${name(t.buyer)}</td><td>${name(t.seller)}</td></tr>`).join("");
}

function renderClub(view) {
  const select = el("club-select");
  populateSelect(select, view.listingOrder.map((s) => [s, s]), null, state.selectedClub);
  if (!state.selectedClub && view.listingOrder.length > 0) state.selectedClub = view.listingOrder[0];
  const symbol = state.selectedClub;
  const listing = view.listings.get(symbol);
  if (!listing) { el("club-price").textContent = ""; return; }

  const last = view.lastPrice.get(symbol) || 0;
  el("club-price").textContent =
    `${listing.name} · ${fmtMoney(last)} (open ${fmtMoney(listing.open)})` +
    `${view.relegated.has(symbol) ? " · RELEGATED" : ""}`;

  const series = downsample(view.priceSeries.get(symbol) || [], 300);
  upsertLineChart(el("club-chart"), "club", series.map((_, i) => i), series,
                  { axes: true, width: 1.5 });

  const holders = [...(function* () {
    for (const [id, bySym] of view.holdings) {
      const qty = bySym.get(symbol);
      if (qty) yield { id, qty };
    }
  })()].sort((a, b) => b.qty - a.qty);
  const name = (id) => (view.accounts.get(id) || { name: "?" }).name;
  el("club-holders").innerHTML = holders.map((h) =>
    `<tr><td>${name(h.id)}</td><td class="num">${fmtInt(h.qty)}</td>` +
    `<td class="num">${((h.qty / listing.issued) * 100).toFixed(1)}%</td></tr>`).join("") ||
    `<tr><td colspan="3" class="empty">no holders yet</td></tr>`;

  const rows = [];
  for (const r of view.results) {
    if (r.home !== symbol && r.away !== symbol) continue;
    const home = r.home === symbol;
    const us = home ? r.hs : r.as;
    const them = home ? r.as : r.hs;
    const cls = us > them ? "result-w" : us < them ? "result-l" : "result-d";
    const perShare = (view.dps.get(r.gw) || new Map()).get(symbol);
    rows.push(`<tr><td>${r.gw}</td><td>${home ? "v" : "@"} ${home ? r.away : r.home}</td>` +
              `<td class="num ${cls}">${us}–${them}</td>` +
              `<td class="num">${perShare !== undefined ? fmtMoney(perShare) : "—"}</td></tr>`);
  }
  el("club-results").innerHTML = rows.reverse().join("") ||
    `<tr><td colspan="4" class="empty">no results yet</td></tr>`;
}

function renderBot(view) {
  const select = el("bot-select");
  const bots = [...view.accounts].filter(([, a]) => !a.isHouse);
  populateSelect(select, bots.map(([id, a]) => [String(id), a.name]), null, state.selectedBot);
  if (!state.selectedBot && bots.length > 0) state.selectedBot = String(bots[0][0]);
  const id = Number(state.selectedBot);
  const account = view.accounts.get(id);
  if (!account) { el("bot-headline").textContent = ""; return; }

  const rank = view.leaderboard.findIndex((row) => row.id === id);
  const row = view.leaderboard[rank];
  el("bot-headline").textContent = row
    ? `#${rank + 1} · ${fmtMoney(row.netWorth)} net · ${fmtMoney(row.cash)} cash · ` +
      `${fmtMoney(account.dividends)} dividends`
    : "";

  const series = (view.netWorthSeries.get(id) || []).slice();
  if (row) series.push({ label: "now", value: row.netWorth });
  upsertLineChart(el("bot-chart"), "bot", series.map((p) => p.label),
                  series.map((p) => p.value), { axes: true, color: "#d29922" });

  const name = (sym) => sym;
  el("bot-holdings").innerHTML =
    [...(view.holdings.get(id) || [])].map(([sym, qty]) =>
      `<tr><td>${name(sym)}</td><td class="num">${fmtInt(qty)}</td>` +
      `<td class="num">${fmtMoney((view.lastPrice.get(sym) || 0) * qty)}</td></tr>`).join("") ||
    `<tr><td colspan="3" class="empty">no holdings</td></tr>`;

  const mine = [];
  for (let i = view.trades.length - 1; i >= 0 && mine.length < 8; i--) {
    const t = view.trades[i];
    if (t.buyer !== id && t.seller !== id) continue;
    const bought = t.buyer === id;
    mine.push(`<tr><td>${t.gw}</td><td>${t.symbol}</td>` +
              `<td class="side-${bought ? "buy" : "sell"}">${bought ? "bought" : "sold"}</td>` +
              `<td class="num">${fmtInt(t.qty)}</td><td class="num">${fmtMoney(t.price)}</td></tr>`);
  }
  el("bot-trade-count").textContent = `(${account.tradeCount} fills)`;
  el("bot-trades").innerHTML = mine.join("") ||
    `<tr><td colspan="5" class="empty">no trades yet</td></tr>`;
}

function renderGameweek(view) {
  const select = el("gw-select");
  const gws = view.boundaries.map((b) => b.gw);
  populateSelect(select, gws.map((gw) => [String(gw), "GW" + gw]), null,
                 state.selectedGw ? String(state.selectedGw) : "");
  const gw = state.selectedGw || (gws.length > 0 ? gws[gws.length - 1] : 0);
  if (gw === 0) {
    el("gw-headline").textContent = "no settled gameweek yet";
    el("gw-fixtures").innerHTML = "";
    el("gw-dividends").innerHTML = "";
    return;
  }

  const perShare = view.dps.get(gw) || new Map();
  el("gw-fixtures").innerHTML = view.results.filter((r) => r.gw === gw).map((r) =>
    `<tr><td>${r.home} v ${r.away}</td><td class="num">${r.hs}–${r.as}</td>` +
    `<td class="num">${perShare.has(r.home) ? fmtMoney(perShare.get(r.home)) : "—"}</td>` +
    `<td class="num">${perShare.has(r.away) ? fmtMoney(perShare.get(r.away)) : "—"}</td></tr>`).join("");

  const name = (id) => (view.accounts.get(id) || { name: "?" }).name;
  const totals = new Map();
  let paid = 0;
  for (const d of view.dividends) {
    if (d.gw !== gw) continue;
    totals.set(d.account_id, (totals.get(d.account_id) || 0) + d.amount);
    paid += d.amount;
  }
  el("gw-dividends").innerHTML = [...totals].sort((a, b) => b[1] - a[1]).map(([id, cents]) =>
    `<tr><td>${name(id)}</td><td class="num">${fmtMoney(cents)}</td></tr>`).join("") ||
    `<tr><td colspan="2" class="empty">no dividends this week</td></tr>`;

  let tradeCount = 0, volume = 0;
  for (const t of view.trades) {
    if (t.gw === gw) { tradeCount += 1; volume += t.qty; }
  }
  el("gw-headline").textContent =
    `${tradeCount} trades · ${fmtInt(volume)} shares · ${fmtMoney(paid)} paid out`;
}

// Rebuild a <select>'s options only when they change; keep the selection.
function populateSelect(select, pairs, blankLabel, selected) {
  const want = (blankLabel !== null ? "|" : "") + pairs.map((p) => p[0]).join("|");
  if (select.dataset.options !== want) {
    select.dataset.options = want;
    let html = blankLabel !== null ? `<option value="">${blankLabel}</option>` : "";
    for (const [value, label] of pairs) html += `<option value="${value}">${label}</option>`;
    select.innerHTML = html;
  }
  if (select.value !== selected) select.value = selected;
}

/* ---------- scrub + selection wiring ---------------------------------------- */

function pauseAt(seq) {
  state.follow = false;
  state.cursor = Math.max(0, Math.min(seq, state.events.length));
  markDirty();
}

el("scrub").addEventListener("input", (event) => pauseAt(Number(event.target.value)));
el("live-btn").addEventListener("click", () => {
  state.follow = true;
  state.cursor = state.events.length;
  markDirty();
});
el("gw-prev").addEventListener("click", () => stepBoundary(-1));
el("gw-next").addEventListener("click", () => stepBoundary(+1));

function stepBoundary(direction) {
  const markers = allBoundaries();
  if (markers.length === 0) return;
  if (direction < 0) {
    for (let i = markers.length - 1; i >= 0; i--) {
      if (markers[i].seq < state.cursor) return pauseAt(markers[i].seq);
    }
    return pauseAt(0);
  }
  for (const marker of markers) {
    if (marker.seq > state.cursor) return pauseAt(marker.seq);
  }
  return pauseAt(state.events.length);
}

el("club-select").addEventListener("change", (e) => { state.selectedClub = e.target.value; markDirty(); });
el("bot-select").addEventListener("change", (e) => { state.selectedBot = e.target.value; markDirty(); });
el("gw-select").addEventListener("change", (e) => { state.selectedGw = Number(e.target.value); markDirty(); });
el("tape-symbol").addEventListener("change", (e) => { state.tapeSymbol = e.target.value; markDirty(); });
el("tape-account").addEventListener("change", (e) => { state.tapeAccount = e.target.value; markDirty(); });

/* ---------- sources: live WebSocket / recording file ------------------------ */

let socket = null;
const setFeedStatus = (status) => { el("feed-status").dataset.state = status; };

el("connect-btn").addEventListener("click", () => {
  if (socket) { socket.close(); socket = null; }
  resetData();
  setFeedStatus("connecting");
  socket = new WebSocket(el("ws-url").value.trim());
  socket.onopen = () => {
    state.connected = true;
    setFeedStatus("up");
    markDirty();
  };
  // Receive-only: the observer protocol has no client->server messages at
  // all, and the server closes anyone who sends one.
  socket.onmessage = (message) => {
    const frame = JSON.parse(message.data);
    if (frame.type === "events") ingest(frame.events);
  };
  socket.onclose = () => {
    state.connected = false;
    setFeedStatus("down");
    markDirty();
  };
  socket.onerror = () => setFeedStatus("down");
});

el("file-input").addEventListener("change", async (event) => {
  const file = event.target.files[0];
  if (!file) return;
  if (socket) { socket.close(); socket = null; }
  const text = await file.text();
  resetData();
  const events = [];
  for (const line of text.split("\n")) {
    if (line.trim().length === 0) continue;
    events.push(JSON.parse(line));
  }
  ingest(events);
  state.follow = true;
  state.cursor = state.events.length;
  setFeedStatus("down");
  markDirty();
  event.target.value = "";  // allow re-loading the same file
});

render();
