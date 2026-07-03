#include "exchange/custody/dividend_engine.hpp"

#include <unordered_map>
#include <utility>

namespace exchange::custody {

DividendEngine::DividendEngine(CustodyLedger& ledger, PersistentStore& store, DividendFormula formula,
                               MarginEngine* margin_engine, bool pool_funded)
    : ledger_(ledger),
      store_(store),
      formula_(std::move(formula)),
      pool_funded_(pool_funded),
      margin_engine_(margin_engine) {
    // Reload prior snapshots + paid gameweeks so lock/payout stay idempotent and
    // record-date holdings survive a restart.
    snapshots_ = store_.load_snapshots();
    for (const auto& row : snapshots_) snapshotted_gw_.insert(row.gameweek);
    for (std::uint32_t gw : store_.load_paid_gameweeks()) paid_gw_.insert(gw);
}

Cents DividendEngine::dividend_per_share(int goals_for, int goals_against) const {
    return custody::dividend_per_share(formula_, goals_for, goals_against);
}

void DividendEngine::snapshot(std::uint32_t gameweek) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshotted_gw_.count(gameweek) != 0) return;  // already locked this gameweek

    for (const auto& pos : ledger_.all_nonzero_positions()) {
        if (pos.account == HOUSE_ACCOUNT) continue;  // dividends go to brokers, not the underwriter
        PositionSnapshot row{gameweek, pos.account, pos.symbol, pos.qty};
        store_.add_snapshot_row(row);
        snapshots_.push_back(row);
    }
    snapshotted_gw_.insert(gameweek);
}

void DividendEngine::pay(std::uint32_t gameweek, const std::vector<Fixture>& gameweek_fixtures,
                         const std::vector<MatchResult>& results) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (paid_gw_.count(gameweek) != 0) return;  // already paid

    std::unordered_map<std::uint64_t, MatchResult> result_by_fixture;
    for (const auto& r : results) {
        if (r.final) result_by_fixture[r.fixture_id] = r;
    }

    // Each club plays once per gameweek, so map symbol -> its dividend-per-share.
    std::unordered_map<Symbol, Cents> dps_by_symbol;
    for (const auto& f : gameweek_fixtures) {
        auto it = result_by_fixture.find(f.fixture_id);
        if (it == result_by_fixture.end()) continue;  // not played / not final
        const MatchResult& r = it->second;
        dps_by_symbol[f.home] = dividend_per_share(r.home_goals, r.away_goals);
        dps_by_symbol[f.away] = dividend_per_share(r.away_goals, r.home_goals);
    }

    // Accounts locked short in some symbol this gameweek -- collected so their
    // margin can be re-checked once every debit has landed (2.5: a dividend
    // debit can itself push an account into breach). Independent of dps so the
    // re-check set matches the the prior behavior exactly.
    std::vector<AccountId> shorted_accounts;
    for (const auto& row : snapshots_) {
        if (row.gameweek == gameweek && row.qty < 0) shorted_accounts.push_back(row.account);
    }

    if (!pool_funded_) {
        // Open economy: each row's dividend is unfunded new
        // money (or a pay-in-lieu debit for a short), credited directly. The
        // pool is never touched.
        for (const auto& row : snapshots_) {
            if (row.gameweek != gameweek) continue;
            auto it = dps_by_symbol.find(row.symbol);
            const Cents dps = it == dps_by_symbol.end() ? 0 : it->second;
            // notional_cents(dps, row.qty) is already negative for a short
            // (locked qty < 0) since dps is never negative -- so a short PAYS
            // the dividend rather than receiving it (pay-in-lieu is mandatory,
            // or shorting across a dividend event would be systematically free
            // money).
            const Cents credit = notional_cents(static_cast<exchange::Price>(dps), row.qty);
            if (credit != 0) ledger_.credit_cash(row.account, credit);
        }
    } else {
        // Closed economy: Two phases under one gameweek:
        //   1. collect every short's pay-in-lieu INTO the pool (conserving), and
        //      total the longs' gross entitlement;
        //   2. pay the longs FROM the pool -- in full if it covers the bill,
        //      otherwise a pro-rata haircut so the pool never goes negative
        //      (a real, visible tuning consequence, not an overdraft).
        // settle_dividend moves cash account<->pool atomically, so Σ(all cash)
        // + pool is invariant across the whole payout.
        Cents total_long_owed = 0;
        for (const auto& row : snapshots_) {
            if (row.gameweek != gameweek) continue;
            auto it = dps_by_symbol.find(row.symbol);
            const Cents dps = it == dps_by_symbol.end() ? 0 : it->second;
            if (dps <= 0) continue;
            const Cents notional = notional_cents(static_cast<exchange::Price>(dps), row.qty);
            if (row.qty < 0) {
                ledger_.settle_dividend(row.account, notional);  // notional < 0: account down, pool up
            } else if (row.qty > 0) {
                total_long_owed += notional;
            }
        }
        // Read the pool ONCE, after short collection: the haircut ratio
        // (pool/total_long_owed) is then fixed, so each row's paid amount is a
        // deterministic floor independent of iteration order, and Σ over longs
        // of floor(owed*pool/total) <= pool -- the pool stays >= 0 even under
        // concurrent fee inflow (which can only raise the real balance further).
        const Cents pool = ledger_.dividend_pool_balance();
        const bool pay_full = total_long_owed <= pool;
        for (const auto& row : snapshots_) {
            if (row.gameweek != gameweek || row.qty <= 0) continue;
            auto it = dps_by_symbol.find(row.symbol);
            const Cents dps = it == dps_by_symbol.end() ? 0 : it->second;
            if (dps <= 0) continue;
            const Cents owed = notional_cents(static_cast<exchange::Price>(dps), row.qty);
            const Cents paid =
                pay_full ? owed
                         : static_cast<Cents>(static_cast<__int128>(owed) * pool / total_long_owed);
            if (paid != 0) ledger_.settle_dividend(row.account, paid);  // pool down, account up
        }
    }

    paid_gw_.insert(gameweek);
    store_.mark_gameweek_paid(gameweek);

    if (margin_engine_ != nullptr && !shorted_accounts.empty()) {
        margin_engine_->on_dividend_paid(gameweek, shorted_accounts);
    }
}

bool DividendEngine::is_snapshotted(std::uint32_t gameweek) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshotted_gw_.count(gameweek) != 0;
}

bool DividendEngine::is_paid(std::uint32_t gameweek) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return paid_gw_.count(gameweek) != 0;
}

}  // namespace exchange::custody
