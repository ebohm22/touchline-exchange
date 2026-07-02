// SyntheticWorldSimulator (plan 2.1): a full synthetic season served through
// the real custody::SeasonProvider interface. These tests pin the structural
// guarantees (a valid double round-robin), the reproducibility discipline
// (same seed -> identical season, different seed -> different season), the
// clock gate (the future is never served), and the statistical sanity of the
// generative model (strength and home advantage show up in aggregate).

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/config.hpp"
#include "exchange/sim/league_table.hpp"
#include "exchange/sim/synthetic_world.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

// Clubs with descending last-season points: C01 strongest ... Cnn weakest.
std::vector<ClubConfig> make_clubs(int n) {
    std::vector<ClubConfig> clubs;
    for (int i = 1; i <= n; ++i) {
        std::string symbol = "C" + std::string(i < 10 ? "0" : "") + std::to_string(i);
        clubs.push_back(ClubConfig{symbol, "Club " + std::to_string(i),
                                   /*last_season_points=*/90 - 4 * (i - 1), /*capacity=*/5'000});
    }
    return clubs;
}

// A world whose whole season has already been played out on the clock.
SyntheticWorldSimulator finished_world(int n_clubs, std::uint64_t seed) {
    return SyntheticWorldSimulator(make_clubs(n_clubs), seed, WorldConfig{},
                                   [] { return std::int64_t{4'000'000'000}; });
}

std::vector<MatchResult> all_results(const SyntheticWorldSimulator& world) {
    std::vector<MatchResult> all;
    for (std::uint32_t gw = 1; gw <= world.total_gameweeks(); ++gw) {
        auto r = world.results(gw);
        all.insert(all.end(), r.begin(), r.end());
    }
    return all;
}

}  // namespace

TEST_CASE("world generates a valid double round-robin calendar", "[sim][world]") {
    auto world = finished_world(6, 42);
    auto fixtures = world.fixtures();

    REQUIRE(world.total_gameweeks() == 10);          // 2 * (6 - 1)
    REQUIRE(fixtures.size() == 30);                  // 6 clubs * 10 gameweeks / 2

    // Every club appears exactly once per gameweek.
    std::map<std::uint32_t, std::set<std::string>> clubs_by_gw;
    for (const auto& f : fixtures) {
        CHECK(f.home != f.away);
        CHECK(clubs_by_gw[f.gameweek].insert(f.home).second);
        CHECK(clubs_by_gw[f.gameweek].insert(f.away).second);
    }
    for (std::uint32_t gw = 1; gw <= 10; ++gw) CHECK(clubs_by_gw[gw].size() == 6);

    // Every ordered (home, away) pair happens exactly once: each pair of clubs
    // meets twice, once at each ground.
    std::set<std::pair<std::string, std::string>> ordered_pairs;
    for (const auto& f : fixtures) CHECK(ordered_pairs.emplace(f.home, f.away).second);
    CHECK(ordered_pairs.size() == 30);

    // All fixtures of a gameweek share one kickoff; gameweeks are spaced weekly.
    WorldConfig cfg;
    for (const auto& f : fixtures) {
        CHECK(f.kickoff_epoch_s ==
              cfg.first_kickoff_epoch_s + static_cast<std::int64_t>(f.gameweek - 1) * cfg.gameweek_spacing_s);
    }
}

TEST_CASE("world with 20 clubs generates the full 38-gameweek season", "[sim][world]") {
    auto world = finished_world(20, 7);
    CHECK(world.total_gameweeks() == 38);
    CHECK(world.fixtures().size() == 380);
    CHECK(world.results(1).size() == 10);
    CHECK(world.results(38).size() == 10);
}

TEST_CASE("world rejects an odd or trivial club count", "[sim][world]") {
    CHECK_THROWS_AS(SyntheticWorldSimulator(make_clubs(5), 1, WorldConfig{}, [] { return std::int64_t{0}; }),
                    std::invalid_argument);
    CHECK_THROWS_AS(SyntheticWorldSimulator({}, 1, WorldConfig{}, [] { return std::int64_t{0}; }),
                    std::invalid_argument);
}

TEST_CASE("same seed reproduces the identical season; different seed does not", "[sim][world]") {
    auto world_a = finished_world(6, 42);
    auto world_b = finished_world(6, 42);
    auto world_c = finished_world(6, 43);

    auto fixtures_equal = [](const std::vector<Fixture>& x, const std::vector<Fixture>& y) {
        if (x.size() != y.size()) return false;
        for (std::size_t i = 0; i < x.size(); ++i) {
            if (x[i].fixture_id != y[i].fixture_id || x[i].gameweek != y[i].gameweek ||
                x[i].home != y[i].home || x[i].away != y[i].away ||
                x[i].kickoff_epoch_s != y[i].kickoff_epoch_s) {
                return false;
            }
        }
        return true;
    };

    CHECK(fixtures_equal(world_a.fixtures(), world_b.fixtures()));
    CHECK(all_results(world_a) == all_results(world_b));

    // A different seed changes the season (pairings and/or scores).
    const bool same_fixtures = fixtures_equal(world_a.fixtures(), world_c.fixtures());
    const bool same_results = all_results(world_a) == all_results(world_c);
    CHECK_FALSE((same_fixtures && same_results));
}

TEST_CASE("results are gated by the clock: the future is never served", "[sim][world]") {
    WorldConfig cfg;
    std::int64_t now = 0;
    SyntheticWorldSimulator world(make_clubs(6), 42, cfg, [&now] { return now; });

    // Before gameweek 1's final whistle: nothing, not even partial rows.
    now = cfg.first_kickoff_epoch_s + cfg.match_duration_s - 1;
    CHECK(world.results(1).empty());
    CHECK(world.results(2).empty());

    // After gameweek 1's final whistle: all of gameweek 1, final, and only it.
    now = cfg.first_kickoff_epoch_s + cfg.match_duration_s;
    auto gw1 = world.results(1);
    REQUIRE(gw1.size() == 3);
    for (const auto& r : gw1) CHECK(r.final);
    CHECK(world.results(2).empty());

    // Result rows correspond to gameweek-1 fixtures.
    std::set<std::uint64_t> gw1_fixture_ids;
    for (const auto& f : world.fixtures()) {
        if (f.gameweek == 1) gw1_fixture_ids.insert(f.fixture_id);
    }
    for (const auto& r : gw1) CHECK(gw1_fixture_ids.count(r.fixture_id) == 1);
}

TEST_CASE("stronger clubs finish above weaker clubs on aggregate", "[sim][world]") {
    // Deterministic for the fixed seed; documents that the rating gap drives
    // outcomes. Top-3-seeded clubs collectively out-point the bottom-3-seeded
    // over a full double round-robin (a 90-vs-70-point seeding gap is ~200 Elo).
    auto world = finished_world(8, 42);
    auto table = league_table(world.fixtures(), all_results(world));
    REQUIRE(table.size() == 8);

    auto points_of = [&](const std::string& symbol) {
        auto it = std::find_if(table.begin(), table.end(),
                               [&](const TableRow& row) { return row.symbol == symbol; });
        REQUIRE(it != table.end());
        return it->points();
    };
    const int strong = points_of("C01") + points_of("C02") + points_of("C03");
    const int weak = points_of("C06") + points_of("C07") + points_of("C08");
    CHECK(strong > weak);

    // Everyone played the full 14-game season.
    for (const auto& row : table) CHECK(row.played == 14);
}

TEST_CASE("home advantage shows up in aggregate goals", "[sim][world]") {
    // Across a full 20-club season (380 matches), home sides collectively
    // outscore away sides for this seed -- the +60 Elo home bump at work.
    auto world = finished_world(20, 42);
    long home_goals = 0;
    long away_goals = 0;
    for (const auto& r : all_results(world)) {
        home_goals += r.home_goals;
        away_goals += r.away_goals;
    }
    CHECK(home_goals > away_goals);
}

TEST_CASE("league table computes standings from public results only", "[sim][world][table]") {
    // Two clubs, two legs: A beats B 2-0 at home; the return leg is drawn 1-1.
    std::vector<Fixture> fixtures{
        Fixture{1, 1, "AAA", "BBB", 1'000},
        Fixture{2, 2, "BBB", "AAA", 2'000},
    };
    std::vector<MatchResult> results{
        MatchResult{1, 2, 0, true},
        MatchResult{2, 1, 1, true},
    };
    auto table = league_table(fixtures, results);
    REQUIRE(table.size() == 2);
    CHECK(table[0].symbol == "AAA");
    CHECK(table[0].points() == 4);
    CHECK(table[0].goal_difference() == 2);
    CHECK(table[1].symbol == "BBB");
    CHECK(table[1].points() == 1);

    // Non-final rows are ignored.
    results[1].final = false;
    auto partial = league_table(fixtures, results);
    CHECK(partial[0].points() == 3);
    CHECK(partial[1].points() == 0);
    CHECK(partial[1].played == 1);
}
