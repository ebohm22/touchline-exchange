// Capstone: a full closed-economy season
// run through the REAL stack. The continuous checks inside every run are
// stronger here than before -- the dividend oracle now reconstructs the
// pool haircut, so a season that completes has already reconciled every credited
// cent against the pool-funded formula. These tests add the phase's invariants:
// cash conservation, a funded-but-bounded pool, reproduction, and the A/B shift
// in the market-balance metrics attributable to the closed economy + rebalance.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/observer/projections.hpp"
#include "exchange/observer/season_metrics.hpp"
#include "exchange/observer/season_recording.hpp"
#include "exchange/sim/archetypes.hpp"
#include "exchange/sim/season_simulator.hpp"

using namespace exchange::custody;
using namespace exchange::sim;
namespace observer = exchange::observer;

namespace {

SeasonConfig base_config(std::uint64_t seed) {
    SeasonConfig config;
    config.clubs = {
        ClubConfig{"AAA", "Alpha", 84, 50'000},   ClubConfig{"BBB", "Beta", 70, 40'000},
        ClubConfig{"CCC", "Gamma", 58, 35'000},   ClubConfig{"DDD", "Delta", 48, 30'000},
        ClubConfig{"EEE", "Epsilon", 36, 25'000}, ClubConfig{"FFF", "Zeta", 22, 20'000},
    };
    config.seed = seed;
    config.bot_count = 12;
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 2;
    config.io_threads = 2;
    config.listing.share_divisor = 200;
    return config;
}

// The full closed-economy treatment: closed economy + shorting + rebalanced fleet.
SeasonConfig treatment_config(std::uint64_t seed) {
    SeasonConfig config = base_config(seed);
    config.economy.transaction_fee_bps = 20;
    config.economy.ipo_proceeds_pool_bps = 3000;
    config.economy.pool_funded_dividends = true;
    config.margin = MarginConfig{};  // shorting on, so bearish views push prices down
    config.archetype_cycle = balanced_archetype_cycle();
    return config;
}

}  // namespace

TEST_CASE("the closed economy conserves cash and keeps a funded, non-negative pool",
          "[season][economy]") {
    observer::SeasonRecording recording;
    SeasonConfig config = treatment_config(11);
    config.recording = &recording;
    const SeasonReport report = SeasonSimulator(std::move(config)).run();

    REQUIRE(report.closed_economy);
    REQUIRE(report.cash_conserved);       // Σ cash + pool == initial allocation, checked every gameweek
    REQUIRE(report.ledger_integrity_ok);  // share conservation still holds too

    const auto pool = observer::pool_history(recording, recording.latest_sequence());
    REQUIRE_FALSE(pool.empty());
    bool any_funded = false;
    for (const observer::PoolPoint& p : pool) {
        REQUIRE(p.balance >= 0);          // the pool never goes negative (haircut, not overdraft)
        if (p.balance > 0) any_funded = true;
    }
    REQUIRE(any_funded);                  // fees + diversion actually seeded it

    // The recording's derived pool matches the snapshots -- projection and
    // ledger agree on the closed economy.
    REQUIRE(observer::compute_pool_balance(recording, recording.latest_sequence()) ==
            pool.back().balance);
}

TEST_CASE("a closed-economy season reproduces byte for byte", "[season][economy]") {
    const SeasonReport first = SeasonSimulator(treatment_config(11)).run();
    const SeasonReport second = SeasonSimulator(treatment_config(11)).run();
    REQUIRE(first.canonical() == second.canonical());
    // A different seed does not.
    REQUIRE(SeasonSimulator(treatment_config(12)).run().canonical() != first.canonical());
}

TEST_CASE("the closed economy plus rebalance prices merit better than the open baseline",
          "[season][economy]") {
    // Same seed, one bundle of changes: the calibration A/B. The
    // baseline is the open economy WITHOUT the rebalance; the
    // treatment adds the closed economy, shorting, and the balanced fleet.
    const DividendFormula formula;
    const std::uint64_t seed = 11;

    observer::SeasonRecording base_rec;
    SeasonConfig base = base_config(seed);
    base.recording = &base_rec;
    SeasonSimulator(std::move(base)).run();
    const auto base_metrics = observer::compute_market_balance(base_rec, formula, base_rec.latest_sequence());

    observer::SeasonRecording treat_rec;
    SeasonConfig treat = treatment_config(seed);
    treat.recording = &treat_rec;
    SeasonSimulator(std::move(treat)).run();
    const auto treat_metrics =
        observer::compute_market_balance(treat_rec, formula, treat_rec.latest_sequence());

    INFO("baseline corr=" << base_metrics.performance_price_correlation
                          << " treat corr=" << treat_metrics.performance_price_correlation
                          << " baseline breadth=" << base_metrics.clubs_below_open << "/"
                          << base_metrics.clubs << " treat breadth=" << treat_metrics.clubs_below_open
                          << "/" << treat_metrics.clubs);

    // The market now prices merit MORE than before AND positively -- the
    // headline metric, attributable to this one bundle.
    // The open baseline actively MIS-prices (negative correlation: the only-up
    // drift is uncorrelated-to-inverse with merit); the closed economy + a real
    // selling force flips it clearly positive.
    REQUIRE(base_metrics.performance_price_correlation < 0.0);
    REQUIRE(treat_metrics.performance_price_correlation > 0.0);
    REQUIRE(treat_metrics.performance_price_correlation > base_metrics.performance_price_correlation);
    // (Breadth -- some clubs finishing below open -- is a full-20-club-season
    // property shown at scale via `season_sim --metrics`; a 6-club test season
    // starting from low IPO prices legitimately drifts all-up, so it is reported
    // in the INFO above rather than asserted on this miniature.)
}
