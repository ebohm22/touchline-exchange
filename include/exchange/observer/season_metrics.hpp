#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/observer/season_recording.hpp"

// Market-balance metrics: the diagnostic numbers that
// turn "prices only go up, that feels wrong" into something testable and
// verifiable against a target. Every metric is a PURE projection over the same
// SeasonRecording the dashboard renders (the same discipline as projections.hpp)
// -- computed the same way for the pre-change baseline and the post-change run,
// so a single-variable A/B attributes any movement to one change.
//
// Archetype identity comes from the account NAME the harness assigned
// (e.g. "fundamentalist_3" -> archetype "fundamentalist"): the recording already
// carries it, so no side-channel into the bot fleet is needed.
namespace exchange::observer {

// Strip a trailing "_<digits>" instance suffix ("momentum_12" -> "momentum");
// names without one ("MarketMaker") are returned unchanged.
std::string archetype_of(const std::string& account_name);

// One club's season price movement paired with its on-pitch performance --
// performance == Σ dividend_per_share(formula, result) over every MatchResult the
// club appears in up to T, the single most important input to the phase's
// headline "is the market pricing merit" correlation.
struct ClubReturn {
    custody::Symbol symbol;
    exchange::Price open_price = 0;
    exchange::Price last_price = 0;
    double price_return = 0.0;  // (last - open) / open
    double performance = 0.0;   // cumulative dividend-formula performance score
};

std::vector<ClubReturn> club_returns(const SeasonRecording& recording,
                                     const custody::DividendFormula& formula,
                                     std::uint64_t up_to_sequence);

struct MarketBalanceMetrics {
    // Breadth: how many of the listed clubs finished below their opening price.
    std::size_t clubs = 0;
    std::size_t clubs_below_open = 0;
    double breadth_below_open = 0.0;  // clubs_below_open / clubs

    // The headline: Pearson correlation of on-pitch performance vs. price
    // return across clubs. Positive and non-trivial == the market prices merit.
    double performance_price_correlation = 0.0;

    // Fundamentalist engagement: the clearest single symptom. A value bot with
    // zero holdings found nothing worth owning on either side.
    std::size_t fundamentalist_bots = 0;
    std::size_t fundamentalist_active = 0;  // holding a non-zero net position
    double fundamentalist_engagement = 0.0;  // active / bots

    // Archetype return dispersion: mean net-worth return grouped by archetype,
    // plus the within/between decomposition (does diversity come from spread
    // inside a group or from groups diverging).
    std::map<std::string, double> archetype_mean_return;
    std::map<std::string, std::size_t> archetype_count;
    double within_group_return_variance = 0.0;
    double between_group_return_variance = 0.0;

    // Float utilization: fraction of each club's issued shares held by
    // non-house accounts (float = issued - house holdings; treasury stays in
    // the house account and is excluded). A high, stable value means the IPO
    // distributed; a chronic large residual means a persistent supply overhang.
    std::map<custody::Symbol, double> float_utilization;
    double avg_float_utilization = 0.0;

    // Price stickiness: fraction of each club's trade prices that stayed within
    // +/- stickiness_band of its opening price. Want this to DROP after the
    // fix, evidence price can sustain genuine moves rather than reverting.
    double stickiness_band = 0.10;
    std::map<custody::Symbol, double> price_stickiness;
    double avg_price_stickiness = 0.0;

    // A deterministic, human-readable one-block report for the CLI / logs.
    std::string summary() const;
};

// stickiness_band is the +/- fraction of opening price a print must stay within
// to count as "stuck" (default 10%).
MarketBalanceMetrics compute_market_balance(const SeasonRecording& recording,
                                            const custody::DividendFormula& formula,
                                            std::uint64_t up_to_sequence, double stickiness_band = 0.10);

}  // namespace exchange::observer
