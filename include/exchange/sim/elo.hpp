#pragma once

#include <cmath>
#include <cstdint>

// The Elo-style strength scale used twice, deliberately (plan 1.2): once as
// the synthetic world's TRUE generative model, and once (independently, with
// private noise) inside every bot's BeliefModel. Both sides seed from the same
// PUBLIC data -- last season's points, the numbers config/clubs.json already
// carries for opening prices -- via the mapping below. The mapping itself is
// public methodology; what is never shared is the world's *evolving true
// state* (see SyntheticWorldSimulator).
namespace exchange::sim {

inline constexpr double kBaseElo = 1500.0;
// Home advantage, on the same scale. Public knowledge: the world's generative
// model applies it and every belief model may assume it.
inline constexpr double kHomeAdvantageElo = 60.0;
// Points -> Elo spread. 6 Elo per point puts last season's table (12..84 pts)
// across ~±215 Elo around the base, i.e. a top-vs-bottom expected score of
// ~0.92 -- strong favourites lose sometimes, which is exactly the variance the
// market needs.
inline constexpr double kEloPerPoint = 6.0;
inline constexpr double kMeanPoints = 52.0;  // league-average points, the scale's anchor

inline double strength_from_points(std::int64_t last_season_points) {
    return kBaseElo + kEloPerPoint * (static_cast<double>(last_season_points) - kMeanPoints);
}

// Inverse of strength_from_points: what points total a rating is "worth".
// Valuation models use this to turn a strength belief back into the same
// points scale the listing's opening-price formula is quoted in.
inline double points_equivalent(double elo) { return kMeanPoints + (elo - kBaseElo) / kEloPerPoint; }

// Standard Elo logistic expectation: P(self beats opp) counting a draw as half.
inline double expected_score(double elo_self, double elo_opp) {
    return 1.0 / (1.0 + std::pow(10.0, (elo_opp - elo_self) / 400.0));
}

}  // namespace exchange::sim
