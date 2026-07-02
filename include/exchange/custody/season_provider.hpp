#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "exchange/custody/types.hpp"

// Fixture + result data behind a mockable interface (D48):
// tests use an in-memory StaticSeasonProvider; production loads a committed JSON
// season file into the same static provider; a live-HTTP provider is a deferred
// drop-in behind this interface. Kickoff times are integer epoch seconds.
namespace exchange::custody {

struct Fixture {
    std::uint64_t fixture_id;
    std::uint32_t gameweek;
    Symbol home;
    Symbol away;
    std::int64_t kickoff_epoch_s;

    friend bool operator==(const Fixture&, const Fixture&) = default;
};

struct MatchResult {
    std::uint64_t fixture_id;
    int home_goals;
    int away_goals;
    bool final;  // false == not yet played (goals meaningless)

    friend bool operator==(const MatchResult&, const MatchResult&) = default;
};

class SeasonProvider {
public:
    virtual ~SeasonProvider() = default;
    virtual std::vector<Fixture> fixtures() const = 0;
    virtual std::vector<MatchResult> results(std::uint32_t gameweek) const = 0;
};

// The default provider: fixtures + results held in memory (built from a JSON
// file, or programmatically in tests).
class StaticSeasonProvider : public SeasonProvider {
public:
    StaticSeasonProvider(std::vector<Fixture> fixtures, std::vector<MatchResult> results)
        : fixtures_(std::move(fixtures)), results_(std::move(results)) {}

    std::vector<Fixture> fixtures() const override { return fixtures_; }

    std::vector<MatchResult> results(std::uint32_t gameweek) const override {
        std::vector<MatchResult> out;
        for (const auto& r : results_) {
            if (gameweek_of(r.fixture_id) == gameweek) out.push_back(r);
        }
        return out;
    }

private:
    std::uint32_t gameweek_of(std::uint64_t fixture_id) const {
        for (const auto& f : fixtures_) {
            if (f.fixture_id == fixture_id) return f.gameweek;
        }
        return 0;
    }

    std::vector<Fixture> fixtures_;
    std::vector<MatchResult> results_;
};

}  // namespace exchange::custody
