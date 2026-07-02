#pragma once

#include <cstdint>
#include <map>
#include <random>
#include <unordered_map>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/season_provider.hpp"

// A bot's PRIVATE, NOISY estimate of each club's strength (plan 2.2). The
// belief-isolation boundary (plan 3.3, the one rule that makes the whole
// simulation meaningful) is enforced by this type's inputs:
//
//   - construction takes only PUBLIC listing data (last season's points --
//     the same rows everyone sees) plus this bot's private seed;
//   - updates take only PUBLIC results (custody::Fixture + MatchResult, the
//     types any subscriber of the season feed can hold).
//
// There is no code path through which a BeliefModel can reach
// SyntheticWorldSimulator's true ratings -- it does not know that type exists.
// Disagreement between bots comes from the private noise at seeding, private
// noise on every update, per-bot reaction weights, and (for the biased-fan
// archetype) a permanent per-club bias that no amount of evidence corrects.
namespace exchange::sim {

struct BeliefParams {
    double initial_noise_sigma = 60.0;  // Elo-scale private perturbation at seeding
    double update_k = 24.0;             // personal Elo reaction weight per result
    double update_noise_sigma = 6.0;    // private misreading of each public result
    // Permanent, evidence-immune skew (Elo points) -- the biased fan's clubs.
    // std::map so iteration order (if ever needed) is deterministic.
    std::map<custody::Symbol, double> bias;
};

class BeliefModel {
public:
    BeliefModel(const std::vector<custody::ClubConfig>& clubs, BeliefParams params, std::uint64_t seed);

    // The bot's current strength estimate (Elo scale), permanent bias included.
    // Unknown symbols read as league-average (kBaseElo).
    double estimated_strength(const custody::Symbol& club) const;

    // Digest one PUBLIC final result: an Elo-style update using the bot's OWN
    // current estimates for the expectation, its own K, and fresh private
    // noise -- i.e. every bot reads the same headline a little differently and
    // re-weights it a little differently. Non-final results are ignored.
    void update_from_result(const custody::Fixture& fixture, const custody::MatchResult& result);

private:
    BeliefParams params_;
    std::mt19937_64 rng_;
    std::unordered_map<custody::Symbol, double> strength_;
};

}  // namespace exchange::sim
