#include "exchange/custody/dividend_engine.hpp"

#include <unordered_map>
#include <utility>

namespace exchange::custody {

DividendEngine::DividendEngine(CustodyLedger& ledger, PersistentStore& store, DividendFormula formula)
    : ledger_(ledger), store_(store), formula_(std::move(formula)) {
    // Reload prior snapshots + paid gameweeks so lock/payout stay idempotent and
    // record-date holdings survive a restart.
    snapshots_ = store_.load_snapshots();
    for (const auto& row : snapshots_) snapshotted_gw_.insert(row.gameweek);
    for (std::uint32_t gw : store_.load_paid_gameweeks()) paid_gw_.insert(gw);
}

Cents DividendEngine::dividend_per_share(int goals_for, int goals_against) const {
    Cents dps = 0;
    if (goals_for > goals_against) {
        dps += formula_.win_base;
    } else if (goals_for == goals_against) {
        dps += formula_.draw_base;
    } else {
        dps += formula_.loss_base;
    }
    dps += formula_.goal_bonus * static_cast<Cents>(goals_for);
    if (goals_against == 0) dps += formula_.clean_sheet_bonus;
    return dps < 0 ? 0 : dps;  // floor at zero (D53)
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

    for (const auto& row : snapshots_) {
        if (row.gameweek != gameweek) continue;
        auto it = dps_by_symbol.find(row.symbol);
        const Cents dps = it == dps_by_symbol.end() ? 0 : it->second;
        const Cents credit = notional_cents(static_cast<exchange::Price>(dps), row.qty);
        if (credit > 0) ledger_.credit_cash(row.account, credit);
    }

    paid_gw_.insert(gameweek);
    store_.mark_gameweek_paid(gameweek);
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
