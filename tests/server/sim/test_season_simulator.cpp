// Phase 7 capstone (plan 2.5): full synthetic seasons run through the REAL
// Phase 1-6 stack -- engine, gateway, custody ledger, house, dividend
// scheduler -- driven by the lock-step SeasonSimulator harness.
//
// Two verification layers are CONTINUOUS inside every run, not separate
// assertions here: every fill is validated against the shadow-book oracle
// (any divergence from the engine's predicted price/qty/counterparty throws),
// and every gameweek's dividend credits are validated against an independent
// hand-rolled oracle over the record-date holdings (any mismatched cent
// throws). A season that completes at all has already passed thousands of
// those checks; the tests below add the phase's behavioral criteria.

#include <cstdint>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/sim/season_simulator.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

// Six clubs, ten gameweeks: big enough for real market dynamics, small enough
// for sanitizer builds. Capacities give 400-1000 shares per club.
SeasonConfig test_config(std::uint64_t seed, std::size_t bots,
                         std::optional<std::string> only_archetype = std::nullopt) {
    SeasonConfig config;
    config.clubs = {
        ClubConfig{"AAA", "Alpha", 84, 50'000},  ClubConfig{"BBB", "Beta", 70, 40'000},
        ClubConfig{"CCC", "Gamma", 58, 35'000},  ClubConfig{"DDD", "Delta", 48, 30'000},
        ClubConfig{"EEE", "Epsilon", 36, 25'000}, ClubConfig{"FFF", "Zeta", 22, 20'000},
    };
    config.seed = seed;
    config.bot_count = bots;
    config.only_archetype = std::move(only_archetype);
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 2;
    config.io_threads = 2;
    // A sim-economy knob: a higher divisor shrinks the house's IPO inventory
    // relative to bot wealth (100-250 shares/club vs 8 x $10k), so the
    // primary market is absorbed in the opening gameweeks and SECONDARY price
    // discovery -- where disagreement sets prices -- carries the season. With
    // the production divisor the giant house ask pins every price at its
    // opening for the whole (short, few-bot) test season.
    config.listing.share_divisor = 200;
    return config;
}

SeasonReport run_season(const SeasonConfig& config) { return SeasonSimulator(config).run(); }

std::int64_t total_price_movement(const SeasonReport& report) {
    // Sum over symbols of (max - min) of gameweek closing prices: a crude but
    // deterministic "did prices actually move" metric.
    std::map<std::string, std::pair<exchange::Price, exchange::Price>> ranges;  // min, max
    for (const auto& gw : report.per_gameweek) {
        for (const auto& [symbol, price] : gw.closing_price) {
            auto [it, inserted] = ranges.try_emplace(symbol, std::make_pair(price, price));
            if (!inserted) {
                it->second.first = std::min(it->second.first, price);
                it->second.second = std::max(it->second.second, price);
            }
        }
    }
    std::int64_t movement = 0;
    for (const auto& [symbol, range] : ranges) movement += range.second - range.first;
    return movement;
}

}  // namespace

TEST_CASE("01 the same seed reproduces a season byte for byte; a different seed does not",
          "[sim][capstone]") {
    const SeasonConfig config = test_config(/*seed=*/42, /*bots=*/8);
    const SeasonReport first = run_season(config);
    const SeasonReport second = run_season(config);

    // The reproducibility discipline (plan 3.4, success criterion 2): every
    // result, every trade count, every closing price, every dividend cent,
    // every leaderboard row -- identical.
    REQUIRE(first.canonical() == second.canonical());

    // And the seed is doing the seeding: a different master seed gives a
    // genuinely different season.
    SeasonConfig other = config;
    other.seed = 43;
    CHECK(run_season(other).canonical() != first.canonical());
}

TEST_CASE("02 disagreement, not bot presence, drives the market", "[sim][capstone]") {
    // Single-archetype sanity run (plan 2.5): fundamentalists trade hard
    // early -- their noisy private priors genuinely disagree, and the house's
    // IPO inventory gets absorbed -- but once beliefs converge around the
    // same public information the market goes QUIET: identical participants
    // have no reason to trade with each other (plan 1.1, observed).
    const SeasonReport fundamentalists_only =
        run_season(test_config(/*seed=*/42, /*bots=*/8, std::string("fundamentalist")));

    // The mixed fleet spans genuinely opposed philosophies (value vs momentum
    // vs reversion vs noise vs fandom vs matchups).
    const SeasonReport mixed = run_season(test_config(/*seed=*/42, /*bots=*/8));

    CHECK(fundamentalists_only.total_trades > 0);  // early sorting is real trading
    CHECK(mixed.total_trades > 0);

    // Once the shared initial-mispricing sort is over, only diversity keeps
    // the market alive. The back half of the single-archetype season is
    // near-dead; the mixed season keeps trading (success criterion 3).
    auto back_half_volume = [](const SeasonReport& report) {
        std::int64_t volume = 0;
        for (const auto& gw : report.per_gameweek) {
            if (gw.gameweek > report.gameweeks_played / 2) volume += gw.volume;
        }
        return volume;
    };
    CHECK(mixed.total_volume >= fundamentalists_only.total_volume);
    CHECK(back_half_volume(mixed) >= 5 * back_half_volume(fundamentalists_only));
    CHECK(back_half_volume(mixed) > 100);  // alive in absolute terms, not just relative

    // And organic price action, not flat lines: closing prices in the mixed
    // run travel several times further than in the converged single-archetype
    // run, and meaningfully in absolute terms (cents summed across clubs).
    CHECK(total_price_movement(mixed) > 3 * total_price_movement(fundamentalists_only));
    CHECK(total_price_movement(mixed) > 200);
}

TEST_CASE("03 dividends, custody, and the leaderboard come out of the real Phase 6 machinery",
          "[sim][capstone]") {
    const SeasonReport report = run_season(test_config(/*seed=*/7, /*bots=*/8));

    // Dividend correctness end-to-end (plan 2.5): the run itself verified
    // every gameweek's credits against an independent oracle computed from
    // the synthetic results and record-date holdings -- here we check the
    // checks had teeth: bots held shares through locks and real cents flowed.
    CHECK(report.total_dividends > 0);
    std::uint32_t gameweeks_with_dividends = 0;
    for (const auto& gw : report.per_gameweek) {
        if (gw.dividends > 0) ++gameweeks_with_dividends;
    }
    CHECK(gameweeks_with_dividends >= 3);  // several gameweeks spot-checked, per the plan

    // The standing custody invariant survived a whole season of trading:
    // issued == house remaining + sum of broker holdings, for every symbol.
    CHECK(report.ledger_integrity_ok);

    // The season completed its full lifecycle on the real machinery.
    CHECK(report.gameweeks_played == 10);
    REQUIRE(report.leaderboard.size() == 8);
    for (std::size_t i = 1; i < report.leaderboard.size(); ++i) {
        CHECK(report.leaderboard[i - 1].net_worth >= report.leaderboard[i].net_worth);
    }
    // Everyone started with $10k; a season of trading redistributes, never
    // vaporizes: every bot still has positive net worth.
    for (const auto& standing : report.leaderboard) CHECK(standing.net_worth > 0);

    // Relegation settled: exactly the configured number of clubs went down,
    // and they are the bottom of the final table.
    REQUIRE(report.relegated.size() == 2);
    REQUIRE(report.final_table.size() == 6);
    CHECK(report.relegated[0] == report.final_table[4].symbol);
    CHECK(report.relegated[1] == report.final_table[5].symbol);
}

TEST_CASE("04 no symbol's book goes permanently dead", "[sim][capstone]") {
    // Degenerate-market check (plan 2.5): the noise/liquidity archetype (plus
    // resting fundamentalist quotes and unsold house inventory) must keep
    // every book alive. "Dead" = zero resting orders at a gameweek close; two
    // consecutive dead closes on one symbol fails the phase's health bar.
    // 16, not 8: a 7th archetype ("skeptic") was added to the fleet
    // cycle, so a fixed 8-bot fleet now carries only one noise/liquidity bot
    // instead of two -- too thin a liquidity floor for this guarantee to hold
    // with confidence. 16 bots gives two full cycles (two noise bots
    // minimum) regardless of how many archetypes the cycle contains.
    const SeasonReport report = run_season(test_config(/*seed=*/42, /*bots=*/16));

    std::map<std::string, int> consecutive_dead;
    for (const auto& gw : report.per_gameweek) {
        for (const auto& [symbol, resting] : gw.resting_orders) {
            if (resting == 0) {
                CHECK(++consecutive_dead[symbol] < 2);
            } else {
                consecutive_dead[symbol] = 0;
            }
        }
    }

    // And the market was genuinely active all season, not just at the open:
    // the back half of the season still trades.
    std::uint64_t late_trades = 0;
    for (const auto& gw : report.per_gameweek) {
        if (gw.gameweek > report.gameweeks_played / 2) late_trades += gw.trades;
    }
    CHECK(late_trades > 0);
}
