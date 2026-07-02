#include "exchange/sim/synthetic_world.hpp"

#include <algorithm>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#include "exchange/sim/elo.hpp"
#include "exchange/sim/random.hpp"

namespace exchange::sim {

SyntheticWorldSimulator::SyntheticWorldSimulator(std::vector<custody::ClubConfig> clubs, std::uint64_t seed,
                                                 WorldConfig config, std::function<std::int64_t()> now)
    : config_(config), clubs_(std::move(clubs)), now_(std::move(now)) {
    if (clubs_.size() < 2 || clubs_.size() % 2 != 0) {
        throw std::invalid_argument("SyntheticWorldSimulator: club count must be even and >= 2");
    }
    total_gameweeks_ = static_cast<std::uint32_t>(2 * (clubs_.size() - 1));
    generate_fixtures(seed);
    generate_results(seed);
}

// Double round-robin via the standard circle method: clubs_.size()-1 rounds,
// then the same rounds mirrored with home/away swapped. The club order is
// shuffled first from the world seed, so pairings-per-gameweek differ season
// to season. Fixture ids are 1-based and sequential in (gameweek, index)
// order; every fixture of gameweek g kicks off at the same instant.
void SyntheticWorldSimulator::generate_fixtures(std::uint64_t seed) {
    const std::size_t n = clubs_.size();
    const std::size_t rounds = n - 1;

    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::mt19937_64 rng(splitmix64(seed ^ 0xF1D0'F1D0'F1D0'F1D0ull));
    std::shuffle(order.begin(), order.end(), rng);

    std::uint64_t next_fixture_id = 1;
    auto kickoff_of = [this](std::uint32_t gameweek) {
        return config_.first_kickoff_epoch_s +
               static_cast<std::int64_t>(gameweek - 1) * config_.gameweek_spacing_s;
    };

    // Circle method: fix order[0]; rotate the rest one step per round.
    std::vector<std::size_t> ring(order.begin() + 1, order.end());
    for (std::size_t round = 0; round < rounds; ++round) {
        std::vector<std::pair<std::size_t, std::size_t>> pairs;
        pairs.emplace_back(order[0], ring[round % ring.size()]);
        for (std::size_t k = 1; k < n / 2; ++k) {
            const std::size_t a = ring[(round + k) % ring.size()];
            const std::size_t b = ring[(round + ring.size() - k) % ring.size()];
            pairs.emplace_back(a, b);
        }
        // Alternate which side is at home per round so home games spread evenly.
        for (std::size_t k = 0; k < pairs.size(); ++k) {
            auto [a, b] = pairs[k];
            const bool a_home = (round + k) % 2 == 0;
            const std::size_t home = a_home ? a : b;
            const std::size_t away = a_home ? b : a;

            const auto first_leg_gw = static_cast<std::uint32_t>(round + 1);
            const auto second_leg_gw = static_cast<std::uint32_t>(round + 1 + rounds);
            fixtures_.push_back(custody::Fixture{next_fixture_id++, first_leg_gw, clubs_[home].symbol,
                                                 clubs_[away].symbol, kickoff_of(first_leg_gw)});
            fixtures_.push_back(custody::Fixture{next_fixture_id++, second_leg_gw, clubs_[away].symbol,
                                                 clubs_[home].symbol, kickoff_of(second_leg_gw)});
        }
    }

    // Sequential ids in (gameweek, then id) order read better in logs and make
    // "fixture id -> gameweek" monotonic; re-number after sorting.
    std::sort(fixtures_.begin(), fixtures_.end(), [](const custody::Fixture& a, const custody::Fixture& b) {
        return a.gameweek != b.gameweek ? a.gameweek < b.gameweek : a.fixture_id < b.fixture_id;
    });
    next_fixture_id = 1;
    for (auto& f : fixtures_) f.fixture_id = next_fixture_id++;
}

// Play the whole season now, in gameweek order (the true Elo trajectory is
// sequential state); visibility is gated later by the clock in results().
void SyntheticWorldSimulator::generate_results(std::uint64_t seed) {
    std::mt19937_64 rng(splitmix64(seed ^ 0x5EA5'0000'5EA5'0000ull));

    // True ratings: seeded from public last-season points, but from here on
    // this map is private evolving state -- deliberately never exposed.
    std::unordered_map<std::string, double> elo;
    for (const auto& club : clubs_) elo[club.symbol] = strength_from_points(club.last_season_points);

    for (const auto& f : fixtures_) {
        const double home_elo = elo[f.home] + config_.home_advantage_elo;
        const double away_elo = elo[f.away];
        const double e_home = expected_score(home_elo, away_elo);

        const double tilt = config_.goals_swing * (2.0 * e_home - 1.0);  // -swing .. +swing
        std::poisson_distribution<int> home_goals_dist(config_.base_goals * (1.0 + tilt));
        std::poisson_distribution<int> away_goals_dist(config_.base_goals * (1.0 - tilt));
        const int home_goals = home_goals_dist(rng);
        const int away_goals = away_goals_dist(rng);

        results_.push_back(custody::MatchResult{f.fixture_id, home_goals, away_goals, true});

        // A hot streak makes a team genuinely stronger in the model, not just
        // luckier: standard Elo update on the true ratings.
        const double score = home_goals > away_goals ? 1.0 : (home_goals == away_goals ? 0.5 : 0.0);
        const double delta = config_.elo_k * (score - e_home);
        elo[f.home] += delta;
        elo[f.away] -= delta;
    }
}

std::vector<custody::Fixture> SyntheticWorldSimulator::fixtures() const { return fixtures_; }

std::vector<custody::MatchResult> SyntheticWorldSimulator::results(std::uint32_t gameweek) const {
    const std::int64_t now = now_();
    std::vector<custody::MatchResult> out;
    for (const auto& f : fixtures_) {
        if (f.gameweek != gameweek) continue;
        if (now < f.kickoff_epoch_s + config_.match_duration_s) continue;  // not played yet
        // results_ is index-aligned with fixture ids (both 1-based sequential).
        out.push_back(results_[f.fixture_id - 1]);
    }
    return out;
}

}  // namespace exchange::sim
