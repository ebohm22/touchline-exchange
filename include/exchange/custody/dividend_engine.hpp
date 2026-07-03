#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/margin_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/custody/types.hpp"

namespace exchange::custody {

// The gameweek dividend engine. Two operations, both idempotent and
// restart-safe (state reloaded from the store):
//   snapshot(gw) at T_lock  -- freezes every broker's holdings into immutable
//     PositionSnapshot rows (POSITIVE or NEGATIVE), so payout never depends on
//     live positions (a broker who sells after lock still gets the
//     locked-quantity dividend).
//   pay(gw, ...) at T_payout -- computes an integer, floored-at-zero
//     dividend-per-share from that gameweek's results and credits each
//     snapshot row's account, once per gameweek. A row locked SHORT (negative
//     qty) is debited rather than credited -- pay-in-lieu is mandatory, not
//     optional, since without it shorting across a dividend event would be
//     systematically free money.
// The formula is pure config (DividendFormula); the mechanics never change.
class DividendEngine {
public:
    // pool_funded selects the payout model: false (default)
    // keeps the the prior behavior -- dividends are unfunded new money,
    // floored per row, the pool untouched; true switches to the closed economy
    // -- longs are paid FROM the DividendPool (pro-rata haircut when it can't
    // cover the gameweek's bill, so it never goes negative) and short
    // pay-in-lieu is collected INTO it. margin_engine
    // is nullable (defaults to no margin system wired) so existing callers/tests
    // that never touch shorting keep compiling unchanged. When set, pay()
    // re-checks every short holder's margin state immediately after
    // crediting/debiting -- a dividend debit can itself push an account into breach.
    DividendEngine(CustodyLedger& ledger, PersistentStore& store, DividendFormula formula,
                   MarginEngine* margin_engine = nullptr, bool pool_funded = false);

    // Record-date snapshot of every broker's holdings (the house is excluded).
    // No-op if this gameweek was already snapshotted (idempotent across restart).
    void snapshot(std::uint32_t gameweek);

    // Credit dividends for a gameweek from its fixtures + results. No-op if the
    // gameweek was already paid. gameweek_fixtures need only cover this gameweek.
    void pay(std::uint32_t gameweek, const std::vector<Fixture>& gameweek_fixtures,
             const std::vector<MatchResult>& results);

    // The dividend per share for a club that scored `goals_for` and conceded
    // `goals_against` this gameweek. Floored at zero (never negative).
    Cents dividend_per_share(int goals_for, int goals_against) const;

    bool is_snapshotted(std::uint32_t gameweek) const;
    bool is_paid(std::uint32_t gameweek) const;

    // Wiring escape hatch for callers (Application) whose member declaration
    // order can't pass margin_engine to the constructor -- MarginEngine itself
    // needs the ledger + a PriceOracle that may not exist yet at the point
    // DividendEngine is constructed. Safe to call once, before any concurrent
    // use (same one-time-wiring discipline as BrokerageContext::prices).
    void set_margin_engine(MarginEngine* margin_engine) { margin_engine_ = margin_engine; }

private:
    CustodyLedger& ledger_;
    PersistentStore& store_;
    DividendFormula formula_;
    bool pool_funded_;
    MarginEngine* margin_engine_;

    mutable std::mutex mutex_;
    std::vector<PositionSnapshot> snapshots_;
    std::unordered_set<std::uint32_t> snapshotted_gw_;
    std::unordered_set<std::uint32_t> paid_gw_;
};

}  // namespace exchange::custody
