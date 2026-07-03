#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "exchange/custody/types.hpp"

// Phase 6 configuration value types (data, not code). Parsed from
// committed JSON by config_loader; all money stays integer cents.
namespace exchange::custody {

// Economics knobs, locked with the user: $10k start,
// total_shares = capacity/50, opening price scaled from last-season points.
struct ListingParams {
    std::int64_t share_divisor = 50;        // total_shares = capacity / divisor
    Cents        base_opening_price = 500;  // cents at zero points
    Cents        point_price_step = 10;     // extra cents per last-season point
    Cents        starting_cash = 1'000'000; // 1,000,000 cents == $10,000
};

// A listed club, sourced once per season from real data.
struct ClubConfig {
    Symbol       symbol;             // e.g. "ARS"
    std::string  full_name;          // "Arsenal"
    std::int64_t last_season_points; // drives the opening price
    Shares       capacity;           // stadium capacity; drives the share count
};

// The per-goal/result weights for the dividend formula. All
// integer cents-per-share; the per-share dividend is floored at zero after
// summation. Used by the DividendEngine.
struct DividendFormula {
    Cents win_base = 50;
    Cents draw_base = 20;
    Cents loss_base = 0;
    Cents goal_bonus = 5;         // per goal scored
    Cents clean_sheet_bonus = 10; // conceded zero
};

// Margin knobs. Opening/increasing a short requires equity >=
// (1 + initial_buffer) * resulting short_liability; once open, equity must
// stay >= maintenance_ratio * current short_liability, marked to market
// continuously. short_interest_cap_fraction bounds aggregate short interest
// per symbol as a fraction of that symbol's total issued shares (the
// aggregate-cap substitute for a real borrow/lend market). grace_window_s is
// how long (in simulated-clock seconds) a maintenance breach may self-cure
// before forced liquidation; 0 means immediate liquidation on breach.
struct MarginConfig {
    double        initial_buffer = 0.5;
    double        maintenance_ratio = 0.30;
    double        short_interest_cap_fraction = 0.40;
    std::int64_t  grace_window_s = 0;
    // Forced-liquidation aggressiveness: each incremental order bounds
    // its marketable limit at (best_ask + liquidation_bound_ticks) -- never an
    // unbounded market order -- and requests at most
    // ceil(remaining_short * liquidation_chunk_fraction) shares, closing the
    // largest short liability first and re-checking after every fill rather
    // than dumping the whole position in one order.
    std::int64_t  liquidation_bound_ticks = 50;
    double        liquidation_chunk_fraction = 0.5;
};

}  // namespace exchange::custody
