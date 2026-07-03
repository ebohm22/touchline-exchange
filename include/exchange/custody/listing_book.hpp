#pragma once

#include "exchange/custody/config.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

// The listing math: deterministic, transparent functions turning a
// club's real-world data into its IPO share count and opening price. Kept pure
// and separate from the scheduling/seeding around it so the formula can be
// retuned in isolation.
namespace exchange::custody {

// total_shares = capacity / divisor (scaled, not raw capacity, so a
// broker's starting cash buys a meaningful stake). Integer division, floored.
Shares total_shares(const ClubConfig& club, const ListingParams& params);

// opening_price = base + last_season_points * point_step (a simple,
// transparent function of last season's performance).
exchange::Price opening_price(const ClubConfig& club, const ListingParams& params);

// Total opening market cap: Σ over clubs of opening_price * total_shares. The
// order-of-magnitude that must be balanced against how much capital the market
// can actually deploy -- too much float relative to capital and price stays
// insensitive to demand however strong bot conviction is.
Cents total_market_cap(const std::vector<ClubConfig>& clubs, const ListingParams& params);

// The share_divisor that would bring total_market_cap to ~= target_market_cap
// (>= 1). Since total_shares = capacity / divisor, market cap scales as
// 1/divisor, so a larger target means a smaller divisor (more shares). Used to
// size float against aggregate deployable capital rather than an arbitrary
// constant -- the second, binding constraint alongside the affordability one.
std::int64_t recommend_share_divisor(const std::vector<ClubConfig>& clubs, const ListingParams& params,
                                     Cents target_market_cap);

}  // namespace exchange::custody
