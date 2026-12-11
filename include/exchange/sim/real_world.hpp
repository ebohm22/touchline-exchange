#pragma once

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

#include "exchange/custody/season_provider.hpp"
#include "exchange/sim/synthetic_world.hpp"  // WorldConfig (shared calendar timing)
#include "exchange/sim/world_source.hpp"

// A real season replayed through the same WorldSource interface the synthetic
// world uses (Phase 13). Given a real fixture list + full results (e.g. the
// 2024/25 Premier League, loaded from config/season_2024_25.json), it serves
// them to the production stack exactly as the synthetic world would -- but the
// outcomes are history, not generated.
//
// Two disciplines mirror the synthetic world precisely so the harness needs no
// special-casing:
//   1. Calendar: every fixture's kickoff is RECOMPUTED from WorldConfig
//      (first_kickoff + (gameweek-1) * spacing), so it lines up with the
//      harness's own kickoff_of() and the Phase 6 lock/payout derivation --
//      the real match dates are irrelevant to the accelerated sim clock.
//   2. Visibility: results(gameweek) returns a result only once its final
//      whistle (kickoff + match_duration) has passed on the injected clock, so
//      no bot ever sees a future result. Belief isolation is identical to the
//      synthetic case.
namespace exchange::sim {

class RealWorldProvider : public WorldSource {
public:
    RealWorldProvider(std::vector<custody::Fixture> fixtures, std::vector<custody::MatchResult> results,
                      WorldConfig config, std::function<std::int64_t()> now);

    std::vector<custody::Fixture> fixtures() const override { return fixtures_; }
    std::vector<custody::MatchResult> results(std::uint32_t gameweek) const override;
    std::uint32_t total_gameweeks() const override { return total_gameweeks_; }

private:
    WorldConfig config_;
    std::function<std::int64_t()> now_;
    std::vector<custody::Fixture> fixtures_;                          // kickoff recomputed from config
    std::unordered_map<std::uint64_t, custody::MatchResult> result_of_;  // fixture id -> result
    std::uint32_t total_gameweeks_ = 0;
};

}  // namespace exchange::sim
