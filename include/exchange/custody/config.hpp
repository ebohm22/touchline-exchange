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

// The dividend-per-share a club earns from one result (goals_for/against),
// floored at zero. The ONE implementation of the formula: the
// DividendEngine (payout), the season harness (its independent oracle), and the
// market-balance performance metric (cumulative on-pitch performance == Σ this over a
// club's results) all call it, so they can never drift apart.
inline Cents dividend_per_share(const DividendFormula& f, int goals_for, int goals_against) {
    Cents dps = goals_for > goals_against    ? f.win_base
                : goals_for == goals_against ? f.draw_base
                                             : f.loss_base;
    dps += f.goal_bonus * static_cast<Cents>(goals_for);
    if (goals_against == 0) dps += f.clean_sheet_bonus;
    return dps < 0 ? 0 : dps;
}

// Economy knobs: the transaction fee + IPO-proceeds diversion
// that fund the DividendPool and turn the money layer from an open economy
// (dividends are new money every gameweek) into a closed one (cash only ever
// MOVES between accounts and the pool). Rates are integer basis points so the
// fee/diversion stays an exact integer of cents -- never a float. Both default to zero: a default-constructed EconomyConfig
// reproduces the prior behavior exactly (no fee, no diversion, an untouched
// pool), so every existing caller/test and any deployment that hasn't opted in
// is byte-for-byte unaffected.
struct EconomyConfig {
    // Charged to EACH side of every fill, as bps of that side's traded notional,
    // debited from the filling account and credited to the pool. e.g. 20 == 0.20%.
    std::int64_t transaction_fee_bps = 0;
    // Fraction of the house/underwriter's IPO-sale proceeds routed to the pool
    // instead of the house's own cash, as bps. e.g. 3000 == 30%. Seeds the pool
    // from the market's own initial capital rather than an external injection.
    std::int64_t ipo_proceeds_pool_bps = 0;
    // The master switch for the closed economy (deliberately one unified
    // mechanism, not separate fee/pool toggles): when true, the
    // DividendEngine pays longs FROM the pool (pro-rata haircut if it can't
    // cover them) and collects short pay-in-lieu INTO the pool. When false
    // (default), dividends are unfunded new money and the pool is never drained
    // -- exactly the prior behavior. The config loader turns this on with the rates.
    bool pool_funded_dividends = false;
};

// The system-level Dividend Pool: a single shared cash balance,
// owned by the CustodyLedger (so every movement into/out of it is under the
// ledger's one mutex, keeping the closed-economy invariant atomically
// checkable). Fees + IPO-diversion + short-side dividend collections fund it;
// long-side dividend payouts draw from it, haircut pro-rata rather than ever
// going negative.
struct DividendPool {
    Cents balance = 0;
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
