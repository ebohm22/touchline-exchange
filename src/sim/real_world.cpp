#include "exchange/sim/real_world.hpp"

#include <algorithm>
#include <utility>

namespace exchange::sim {

RealWorldProvider::RealWorldProvider(std::vector<custody::Fixture> fixtures,
                                     std::vector<custody::MatchResult> results, WorldConfig config,
                                     std::function<std::int64_t()> now)
    : config_(config), now_(std::move(now)), fixtures_(std::move(fixtures)) {
    // Recompute every kickoff onto the harness's own weekly calendar, so real
    // match dates never diverge from kickoff_of()/the lock-payout window; the
    // gameweek grouping in the data is all that carries over.
    for (auto& f : fixtures_) {
        f.kickoff_epoch_s = config_.first_kickoff_epoch_s +
                            static_cast<std::int64_t>(f.gameweek - 1) * config_.gameweek_spacing_s;
        total_gameweeks_ = std::max(total_gameweeks_, f.gameweek);
    }
    for (auto& r : results) result_of_.emplace(r.fixture_id, r);
}

std::vector<custody::MatchResult> RealWorldProvider::results(std::uint32_t gameweek) const {
    const std::int64_t now = now_();
    std::vector<custody::MatchResult> out;
    for (const auto& f : fixtures_) {
        if (f.gameweek != gameweek) continue;
        if (now < f.kickoff_epoch_s + config_.match_duration_s) continue;  // not played yet
        const auto it = result_of_.find(f.fixture_id);
        if (it != result_of_.end()) out.push_back(it->second);
    }
    return out;
}

}  // namespace exchange::sim
