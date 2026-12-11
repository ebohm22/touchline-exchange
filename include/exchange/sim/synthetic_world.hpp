#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/sim/elo.hpp"
#include "exchange/sim/world_source.hpp"

// The synthetic world (plan 2.1): a full season of fixtures and results
// generated from an Elo model + seeded randomness, served through the SAME
// custody::SeasonProvider interface the real Phase 6 dividend engine and
// scheduler are written against (D48). The production stack cannot tell it is
// being fed a simulation -- that is the property that makes every simulated
// season a genuine test of the real dividend/custody code path (plan 3.1).
//
// THE ONE HARD RULE (plan 3.3 / 4.1): the true, evolving Elo state is private
// to this class and has NO accessor. Bots may see only what this interface
// publishes -- fixtures, and results whose final whistle has passed on the
// injected clock. A bot reading the true ratings would collapse the market
// into "everyone agrees, nobody trades" -- silently.
namespace exchange::sim {

struct WorldConfig {
    // Calendar: every fixture of gameweek g kicks off at
    // first_kickoff_epoch_s + (g-1) * gameweek_spacing_s. One shared kickoff
    // per gameweek keeps the Phase 6 lock/payout window derivation trivial
    // (lock = kickoff - 1h, payout = kickoff + 2h + 24h, well inside the next
    // gameweek's lock).
    std::int64_t first_kickoff_epoch_s = 1'786'012'800;
    std::int64_t gameweek_spacing_s = 7 * 24 * 3600;
    std::int64_t match_duration_s = 2 * 3600;

    double home_advantage_elo = kHomeAdvantageElo;  // added to the home side's rating for the match
    double elo_k = 32.0;                            // true-model update weight after each result

    // Goals model: each side's score is Poisson with a mean swung around
    // base_goals by the Elo expectation, so score margins correlate with the
    // rating gap but keep real variance -- upsets and "brilliant losing
    // performances" fall out naturally instead of being special-cased.
    double base_goals = 1.30;
    double goals_swing = 0.85;  // lambda in base*(1 ± swing) as expectation goes 0..1
};

class SyntheticWorldSimulator : public WorldSource {
public:
    // clubs: the public listing data (symbol + last season's points), the same
    // rows the Phase 6 listing uses for opening prices. Initial true ratings
    // are seeded from those points via elo.hpp's public mapping, then evolve
    // privately after every simulated result. `now` is the injected clock that
    // gates result visibility (epoch seconds; e.g. SimulatedClock::fn()).
    // Requires an even, non-zero club count (a round-robin needs pairs);
    // throws std::invalid_argument otherwise -- config errors are fatal at
    // startup, same policy as the config loaders.
    SyntheticWorldSimulator(std::vector<custody::ClubConfig> clubs, std::uint64_t seed, WorldConfig config,
                            std::function<std::int64_t()> now);

    // --- custody::SeasonProvider (what the production stack sees) ---
    std::vector<custody::Fixture> fixtures() const override;
    // Only fixtures whose final whistle (kickoff + match_duration) has passed
    // on the injected clock are returned, all marked final -- the future is
    // never served, to anyone.
    std::vector<custody::MatchResult> results(std::uint32_t gameweek) const override;

    std::uint32_t total_gameweeks() const override { return total_gameweeks_; }

private:
    void generate_fixtures(std::uint64_t seed);
    void generate_results(std::uint64_t seed);

    WorldConfig config_;
    std::vector<custody::ClubConfig> clubs_;
    std::function<std::int64_t()> now_;
    std::uint32_t total_gameweeks_ = 0;

    std::vector<custody::Fixture> fixtures_;
    // The full season's results, generated up front in gameweek order (the Elo
    // trajectory is sequential); results() gates what is visible by the clock.
    std::vector<custody::MatchResult> results_;
};

}  // namespace exchange::sim
