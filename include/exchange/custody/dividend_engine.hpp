#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/custody/types.hpp"

namespace exchange::custody {

// The gameweek dividend engine. Two operations, both idempotent and
// restart-safe (state reloaded from the store):
//   snapshot(gw) at T_lock  -- freezes every broker's holdings into immutable
//     PositionSnapshot rows, so payout never depends on live positions (a broker
//     who sells after lock still gets the locked-quantity dividend).
//   pay(gw, ...) at T_payout -- computes an integer, floored-at-zero
//     dividend-per-share from that gameweek's results and credits each snapshot
//     row's account, once per gameweek.
// The formula is pure config (DividendFormula); the mechanics never change.
class DividendEngine {
public:
    DividendEngine(CustodyLedger& ledger, PersistentStore& store, DividendFormula formula);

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

private:
    CustodyLedger& ledger_;
    PersistentStore& store_;
    DividendFormula formula_;

    mutable std::mutex mutex_;
    std::vector<PositionSnapshot> snapshots_;
    std::unordered_set<std::uint32_t> snapshotted_gw_;
    std::unordered_set<std::uint32_t> paid_gw_;
};

}  // namespace exchange::custody
