#pragma once

#include <cstdint>

#include "exchange/custody/config.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/sim/belief_model.hpp"
#include "exchange/types.hpp"

// Converts a strength belief into a fair-value price for a club's stock
// (plan 2.2). Two components, both derived from PUBLIC methodology:
//
//   base      -- the listing's own points->price mapping (base_opening_price +
//                point_price_step * points-equivalent of the believed strength):
//                at zero noise this reproduces the opening price exactly, so
//                the market opens near fair and diverges as beliefs do.
//   dividends -- expected dividend flow per share over the bot's OWN horizon.
//                Deliberately myopic (a few gameweeks, per-bot): the full
//                season's dividend stream is large relative to prices, and a
//                bot that valued all of it would never sell -- bounded
//                horizons are what keep the market two-sided.
//
// Per-bot optimism (multiplicative tilt) and market anchoring (a weight
// blending toward the current traded price) add the heterogeneous "different
// models, different opinions" dimension on top of belief noise.
namespace exchange::sim {

struct ValuationParams {
    double optimism = 1.0;                       // multiplicative tilt on model value
    double market_anchor = 0.0;                  // 0 = pure model .. 1 = pure market price
    std::uint32_t dividend_horizon_gameweeks = 4;  // how far ahead this bot values payouts
};

class ValuationModel {
public:
    ValuationModel(custody::ListingParams listing, custody::DividendFormula formula, ValuationParams params);

    // Fair value in cents for one club. remaining_gameweeks bounds the
    // dividend horizon near season end; market_price is the last traded price
    // (used only for anchoring). Always >= 1.
    exchange::Price fair_value(const custody::Symbol& club, const BeliefModel& belief,
                               std::uint32_t remaining_gameweeks, exchange::Price market_price) const;

    // The expected per-gameweek dividend per share for a club of the given
    // strength (cents, fractional): win/draw probabilities against a
    // league-average opponent applied to the public formula weights.
    double expected_dividend_per_gameweek(double estimated_strength) const;

private:
    custody::ListingParams listing_;
    custody::DividendFormula formula_;
    ValuationParams params_;
};

}  // namespace exchange::sim
