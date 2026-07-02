#include "exchange/sim/valuation_model.hpp"

#include <algorithm>
#include <cmath>

#include "exchange/sim/elo.hpp"

namespace exchange::sim {

namespace {
// Rough public priors for the dividend estimate: a league-typical draw rate,
// goals scaling with win expectation, clean sheets tracking strength. These
// are heuristics every bot shares; their DISAGREEMENT comes from the strength
// estimate fed in, not from the arithmetic.
constexpr double kDrawRate = 0.25;
constexpr double kGoalsPerWinExpectation = 2.6;  // expected goals scale at expectation 1.0
constexpr double kCleanSheetAtEvenStrength = 0.30;
}  // namespace

ValuationModel::ValuationModel(custody::ListingParams listing, custody::DividendFormula formula,
                               ValuationParams params)
    : listing_(listing), formula_(formula), params_(params) {}

double ValuationModel::expected_dividend_per_gameweek(double estimated_strength) const {
    const double e = expected_score(estimated_strength, kBaseElo);  // vs a league-average side
    const double p_draw = kDrawRate;
    const double p_win = std::max(0.0, e - p_draw / 2.0);  // e counts a draw as half
    const double p_loss = std::max(0.0, 1.0 - p_win - p_draw);
    const double expected_goals = kGoalsPerWinExpectation * e;
    const double p_clean_sheet = std::clamp(kCleanSheetAtEvenStrength * 2.0 * e, 0.0, 0.9);

    return p_win * static_cast<double>(formula_.win_base) +
           p_draw * static_cast<double>(formula_.draw_base) +
           p_loss * static_cast<double>(formula_.loss_base) +
           expected_goals * static_cast<double>(formula_.goal_bonus) +
           p_clean_sheet * static_cast<double>(formula_.clean_sheet_bonus);
}

exchange::Price ValuationModel::fair_value(const custody::Symbol& club, const BeliefModel& belief,
                                           std::uint32_t remaining_gameweeks,
                                           exchange::Price market_price) const {
    const double strength = belief.estimated_strength(club);

    // The listing's own (public) points -> opening-price mapping, applied to
    // the believed strength instead of last season's actual points.
    const double base = static_cast<double>(listing_.base_opening_price) +
                        static_cast<double>(listing_.point_price_step) * points_equivalent(strength);

    const std::uint32_t horizon = std::min(params_.dividend_horizon_gameweeks, remaining_gameweeks);
    const double dividends = static_cast<double>(horizon) * expected_dividend_per_gameweek(strength);

    double fair = params_.optimism * (base + dividends);
    fair = (1.0 - params_.market_anchor) * fair +
           params_.market_anchor * static_cast<double>(market_price);

    const double clamped = std::max(1.0, std::round(fair));
    return static_cast<exchange::Price>(clamped);
}

}  // namespace exchange::sim
