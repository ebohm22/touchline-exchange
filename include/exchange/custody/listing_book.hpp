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

}  // namespace exchange::custody
