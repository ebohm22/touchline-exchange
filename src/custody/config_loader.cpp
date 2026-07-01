#include "exchange/custody/config_loader.hpp"

#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace exchange::custody {

namespace {

using json = nlohmann::json;

json read_json_file(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("config: cannot open " + path);
    json j = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) throw std::runtime_error("config: malformed JSON in " + path);
    return j;
}

Cents get_or(const json& j, const char* key, Cents fallback) {
    return j.contains(key) && j[key].is_number() ? j[key].get<Cents>() : fallback;
}

}  // namespace

std::vector<ClubConfig> load_clubs(const std::string& path) {
    json j = read_json_file(path);
    if (!j.contains("clubs") || !j["clubs"].is_array()) {
        throw std::runtime_error("config: '" + path + "' must contain a 'clubs' array");
    }
    std::vector<ClubConfig> clubs;
    for (const auto& c : j["clubs"]) {
        clubs.push_back(ClubConfig{c.at("symbol").get<std::string>(), c.at("full_name").get<std::string>(),
                                   c.at("last_season_points").get<std::int64_t>(),
                                   c.at("capacity").get<Shares>()});
    }
    if (clubs.empty()) throw std::runtime_error("config: '" + path + "' lists no clubs");
    return clubs;
}

DividendFormula load_dividend_formula(const std::string& path) {
    json j = read_json_file(path);
    DividendFormula f;  // defaults for any missing key
    f.win_base = get_or(j, "win_base", f.win_base);
    f.draw_base = get_or(j, "draw_base", f.draw_base);
    f.loss_base = get_or(j, "loss_base", f.loss_base);
    f.goal_bonus = get_or(j, "goal_bonus", f.goal_bonus);
    f.clean_sheet_bonus = get_or(j, "clean_sheet_bonus", f.clean_sheet_bonus);
    return f;
}

StaticSeasonProvider load_static_season(const std::string& path) {
    json j = read_json_file(path);
    std::vector<Fixture> fixtures;
    for (const auto& f : j.value("fixtures", json::array())) {
        fixtures.push_back(Fixture{f.at("fixture_id").get<std::uint64_t>(),
                                   f.at("gameweek").get<std::uint32_t>(), f.at("home").get<std::string>(),
                                   f.at("away").get<std::string>(),
                                   f.at("kickoff_epoch_s").get<std::int64_t>()});
    }
    std::vector<MatchResult> results;
    for (const auto& r : j.value("results", json::array())) {
        results.push_back(MatchResult{r.at("fixture_id").get<std::uint64_t>(), r.at("home_goals").get<int>(),
                                      r.at("away_goals").get<int>(), r.value("final", true)});
    }
    return StaticSeasonProvider(std::move(fixtures), std::move(results));
}

}  // namespace exchange::custody
