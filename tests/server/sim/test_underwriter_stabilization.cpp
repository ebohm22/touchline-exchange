// The underwriter's bounded stabilization window: within it the house reprices
// its declining IPO ask; at the window boundary it retires any unsold inventory
// to inert treasury -- withdrawn from the book, excluded from float, no
// permanent supply wall. The run is the usual continuous differential test, so
// a completed season already proves the reprice/retire stayed in lock-step with
// the real engine; the cases below add the behavioral bar.

#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/sim/season_simulator.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

SeasonConfig base_config(std::uint64_t seed) {
    SeasonConfig config;
    config.clubs = {
        ClubConfig{"AAA", "Alpha", 84, 50'000},   ClubConfig{"BBB", "Beta", 70, 40'000},
        ClubConfig{"CCC", "Gamma", 58, 35'000},   ClubConfig{"DDD", "Delta", 48, 30'000},
        ClubConfig{"EEE", "Epsilon", 36, 25'000}, ClubConfig{"FFF", "Zeta", 22, 20'000},
    };
    config.seed = seed;
    config.bot_count = 10;
    config.max_gameweeks = 8;
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 2;
    config.io_threads = 2;
    config.listing.share_divisor = 200;
    return config;
}

}  // namespace

TEST_CASE("the underwriter retires unsold inventory to treasury at the window boundary",
          "[season][underwriter]") {
    SeasonConfig config = base_config(/*seed=*/7);
    // A large float (small divisor) and a short window guarantee the fleet
    // cannot absorb the whole IPO before the boundary -- so there is a real
    // unsold remainder to convert to treasury.
    config.listing.share_divisor = 50;
    config.stabilization_window_gameweeks = 2;
    config.stabilization_price_decline = 0.02;

    const SeasonReport report = SeasonSimulator(std::move(config)).run();

    // Some clubs did not fully distribute within the window, so their remainder
    // was converted to treasury (a positive, finite quantity).
    REQUIRE_FALSE(report.treasury.empty());
    for (const auto& [symbol, shares] : report.treasury) {
        (void)symbol;
        REQUIRE(shares > 0);
    }
    // Share conservation still holds -- treasury shares stay in the house
    // account (issued == house_remaining + Σ brokers), they are just no longer
    // resting on the book.
    REQUIRE(report.ledger_integrity_ok);
}

TEST_CASE("stabilization disabled leaves the house resting statically (no treasury)",
          "[season][underwriter]") {
    // window 0 == the pre-Phase-12 behavior: the house never retires.
    const SeasonReport report = SeasonSimulator(base_config(/*seed=*/7)).run();
    REQUIRE(report.treasury.empty());
    REQUIRE(report.ledger_integrity_ok);
}

TEST_CASE("a stabilization-window season reproduces byte for byte", "[season][underwriter]") {
    auto with_window = [](std::uint64_t seed) {
        SeasonConfig config = base_config(seed);
        config.stabilization_window_gameweeks = 3;
        config.stabilization_price_decline = 0.04;
        return config;
    };
    const SeasonReport first = SeasonSimulator(with_window(7)).run();
    const SeasonReport second = SeasonSimulator(with_window(7)).run();
    REQUIRE(first.canonical() == second.canonical());
    REQUIRE(first.treasury == second.treasury);
}
