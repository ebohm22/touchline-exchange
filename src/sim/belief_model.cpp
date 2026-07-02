#include "exchange/sim/belief_model.hpp"

#include <utility>

#include "exchange/sim/elo.hpp"
#include "exchange/sim/random.hpp"

namespace exchange::sim {

BeliefModel::BeliefModel(const std::vector<custody::ClubConfig>& clubs, BeliefParams params,
                         std::uint64_t seed)
    : params_(std::move(params)), rng_(splitmix64(seed ^ 0xBE11'EF00'BE11'EF00ull)) {
    // Seed from the public points->Elo mapping (the same methodology the world
    // uses -- that part is public), then perturb with this bot's private noise.
    // Iterate the clubs vector, never a map, so the rng draw order is fixed.
    std::normal_distribution<double> noise(0.0, params_.initial_noise_sigma);
    for (const auto& club : clubs) {
        strength_[club.symbol] = strength_from_points(club.last_season_points) + noise(rng_);
    }
}

double BeliefModel::estimated_strength(const custody::Symbol& club) const {
    auto it = strength_.find(club);
    double estimate = it == strength_.end() ? kBaseElo : it->second;
    auto bias = params_.bias.find(club);
    if (bias != params_.bias.end()) estimate += bias->second;
    return estimate;
}

void BeliefModel::update_from_result(const custody::Fixture& fixture, const custody::MatchResult& result) {
    if (!result.final) return;
    auto home_it = strength_.find(fixture.home);
    auto away_it = strength_.find(fixture.away);
    if (home_it == strength_.end() || away_it == strength_.end()) return;

    // Expectation from the bot's own (unbiased-by-fandom) working estimates;
    // home advantage is public knowledge.
    const double e_home = expected_score(home_it->second + kHomeAdvantageElo, away_it->second);
    const double score =
        result.home_goals > result.away_goals ? 1.0 : (result.home_goals == result.away_goals ? 0.5 : 0.0);

    std::normal_distribution<double> noise(0.0, params_.update_noise_sigma);
    const double delta = params_.update_k * (score - e_home) + noise(rng_);
    home_it->second += delta;
    away_it->second -= delta;
}

}  // namespace exchange::sim
