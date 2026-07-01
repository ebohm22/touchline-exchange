#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"

namespace exchange::server::app {

// One leaderboard row: a broker's identity and final net worth.
struct LeaderboardEntry {
    custody::AccountId id;
    std::string broker_name;
    custody::Cents net_worth;
};

// Season-end authority. Because relegation is an end-of-season
// event, it coincides with the final net-worth snapshot -- there is no mid-season
// delisting. It:
//   - freezes trading (a flag the gateway checks; no engine change),
//   - computes the final net-worth leaderboard, and
//   - cashes out holders of relegated clubs at the final traded price.
// It owns the freeze flag; the gateway reads its address via BrokerageContext.
class SeasonController {
public:
    SeasonController(custody::CustodyLedger& ledger, custody::AccountRegistry& registry);

    void freeze();
    bool is_frozen() const { return frozen_.load(); }
    const std::atomic<bool>* freeze_flag() const { return &frozen_; }

    // Final net-worth ranking (highest first), valued at `prices`.
    std::vector<LeaderboardEntry> leaderboard(const custody::PriceOracle& prices) const;

    // For each relegated symbol, credit every broker holder qty*final_price cash
    // and zero their position (cash out at final
    // price as part of the same season-end valuation). The house's unsold
    // inventory is written off, not converted.
    void settle_relegation(const std::vector<custody::Symbol>& relegated,
                           const custody::PriceOracle& final_prices);

private:
    custody::CustodyLedger& ledger_;
    custody::AccountRegistry& registry_;
    std::atomic<bool> frozen_{false};
};

}  // namespace exchange::server::app
