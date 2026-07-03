// config_loader specification: parsing clubs, the dividend formula, and the
// season fixtures/results from JSON (defaults applied for missing formula keys).

#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/config_loader.hpp"

using namespace exchange::custody;

namespace {
std::string write_temp(const std::string& contents) {
    std::random_device rd;
    auto path = (std::filesystem::temp_directory_path() / ("mx_cfg_" + std::to_string(rd()) + ".json")).string();
    std::ofstream(path) << contents;
    return path;
}
}  // namespace

TEST_CASE("01 load_clubs parses club records", "[config-loader]") {
    auto path = write_temp(R"({"clubs":[
        {"symbol":"ARS","full_name":"Arsenal","last_season_points":74,"capacity":60704},
        {"symbol":"BUR","full_name":"Burnley","last_season_points":24,"capacity":21944}]})");
    auto clubs = load_clubs(path);
    REQUIRE(clubs.size() == 2);
    REQUIRE(clubs[0].symbol == "ARS");
    REQUIRE(clubs[0].capacity == 60704);
    REQUIRE(clubs[1].last_season_points == 24);
    std::filesystem::remove(path);
}

TEST_CASE("02 load_dividend_formula applies defaults for missing keys", "[config-loader]") {
    auto path = write_temp(R"({"win_base":100,"goal_bonus":7})");
    auto f = load_dividend_formula(path);
    REQUIRE(f.win_base == 100);
    REQUIRE(f.goal_bonus == 7);
    REQUIRE(f.draw_base == DividendFormula{}.draw_base);  // default preserved
    std::filesystem::remove(path);
}

TEST_CASE("03 load_static_season parses fixtures and results by gameweek", "[config-loader]") {
    auto path = write_temp(R"({
        "fixtures":[{"fixture_id":1,"gameweek":1,"home":"ARS","away":"CHE","kickoff_epoch_s":1000000}],
        "results":[{"fixture_id":1,"home_goals":2,"away_goals":0,"final":true}]})");
    auto season = load_static_season(path);
    REQUIRE(season.fixtures().size() == 1);
    REQUIRE(season.fixtures()[0].home == "ARS");
    auto gw1 = season.results(1);
    REQUIRE(gw1.size() == 1);
    REQUIRE(gw1[0].home_goals == 2);
    std::filesystem::remove(path);
}

TEST_CASE("04 a missing config file throws rather than crashing", "[config-loader]") {
    REQUIRE_THROWS(load_clubs("/no/such/path/clubs.json"));
}

TEST_CASE("05 load_margin_config applies defaults for missing keys", "[config-loader]") {
    auto path = write_temp(R"({"initial_buffer":0.75,"maintenance_ratio":0.25,"liquidation_bound_ticks":80})");
    auto m = load_margin_config(path);
    REQUIRE(m.initial_buffer == 0.75);
    REQUIRE(m.maintenance_ratio == 0.25);
    REQUIRE(m.liquidation_bound_ticks == 80);
    REQUIRE(m.short_interest_cap_fraction == MarginConfig{}.short_interest_cap_fraction);
    REQUIRE(m.grace_window_s == MarginConfig{}.grace_window_s);
    REQUIRE(m.liquidation_chunk_fraction == MarginConfig{}.liquidation_chunk_fraction);
    std::filesystem::remove(path);
}

TEST_CASE("06 load_margin_config on a missing file throws", "[config-loader]") {
    REQUIRE_THROWS(load_margin_config("/no/such/path/margin.json"));
}
