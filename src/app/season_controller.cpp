#include "exchange/app/season_controller.hpp"

#include <algorithm>
#include <unordered_set>

namespace exchange::server::app {

SeasonController::SeasonController(custody::CustodyLedger& ledger, custody::AccountRegistry& registry)
    : ledger_(ledger), registry_(registry) {}

void SeasonController::freeze() { frozen_.store(true); }

std::vector<LeaderboardEntry> SeasonController::leaderboard(const custody::PriceOracle& prices) const {
    std::vector<LeaderboardEntry> rows;
    for (const auto& account : registry_.all_accounts()) {
        rows.push_back(LeaderboardEntry{account.id, account.broker_name,
                                        ledger_.net_worth(account.id, prices).total});
    }
    std::sort(rows.begin(), rows.end(),
              [](const LeaderboardEntry& a, const LeaderboardEntry& b) { return a.net_worth > b.net_worth; });
    return rows;
}

void SeasonController::settle_relegation(const std::vector<custody::Symbol>& relegated,
                                         const custody::PriceOracle& final_prices) {
    const std::unordered_set<custody::Symbol> relegated_set(relegated.begin(), relegated.end());
    for (const auto& pos : ledger_.all_nonzero_positions()) {
        if (pos.account == custody::HOUSE_ACCOUNT) continue;  // house inventory is written off, not cashed out
        if (relegated_set.count(pos.symbol) == 0) continue;
        const custody::Cents proceeds =
            custody::notional_cents(final_prices.last_price(pos.symbol), pos.qty);
        ledger_.credit_cash(pos.account, proceeds);
        ledger_.set_position_to_zero(pos.account, pos.symbol);
    }
}

}  // namespace exchange::server::app
