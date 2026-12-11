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

double dbl_or(const json& j, const char* key, double fallback) {
    return j.contains(key) && j[key].is_number() ? j[key].get<double>() : fallback;
}

std::int64_t i64_or(const json& j, const char* key, std::int64_t fallback) {
    return j.contains(key) && j[key].is_number() ? j[key].get<std::int64_t>() : fallback;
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

SeasonData load_season_data(const std::string& path) {
    json j = read_json_file(path);
    SeasonData data;
    for (const auto& f : j.value("fixtures", json::array())) {
        data.fixtures.push_back(Fixture{f.at("fixture_id").get<std::uint64_t>(),
                                        f.at("gameweek").get<std::uint32_t>(),
                                        f.at("home").get<std::string>(), f.at("away").get<std::string>(),
                                        f.value("kickoff_epoch_s", std::int64_t{0})});
    }
    for (const auto& r : j.value("results", json::array())) {
        data.results.push_back(MatchResult{r.at("fixture_id").get<std::uint64_t>(),
                                           r.at("home_goals").get<int>(), r.at("away_goals").get<int>(),
                                           r.value("final", true)});
    }
    return data;
}

StaticSeasonProvider load_static_season(const std::string& path) {
    SeasonData data = load_season_data(path);
    return StaticSeasonProvider(std::move(data.fixtures), std::move(data.results));
}

MarginConfig load_margin_config(const std::string& path) {
    json j = read_json_file(path);
    MarginConfig m;  // any absent key keeps its default
    m.initial_buffer = dbl_or(j, "initial_buffer", m.initial_buffer);
    m.maintenance_ratio = dbl_or(j, "maintenance_ratio", m.maintenance_ratio);
    m.short_interest_cap_fraction = dbl_or(j, "short_interest_cap_fraction", m.short_interest_cap_fraction);
    m.grace_window_s = i64_or(j, "grace_window_s", m.grace_window_s);
    m.liquidation_bound_ticks = i64_or(j, "liquidation_bound_ticks", m.liquidation_bound_ticks);
    m.liquidation_chunk_fraction = dbl_or(j, "liquidation_chunk_fraction", m.liquidation_chunk_fraction);
    return m;
}

EconomyConfig load_economy_config(const std::string& path) {
    json j = read_json_file(path);
    EconomyConfig e;
    e.transaction_fee_bps = i64_or(j, "transaction_fee_bps", e.transaction_fee_bps);
    e.ipo_proceeds_pool_bps = i64_or(j, "ipo_proceeds_pool_bps", e.ipo_proceeds_pool_bps);
    // Loading the file IS the opt-in: default the closed economy on, overridable.
    e.pool_funded_dividends =
        j.contains("pool_funded") && j["pool_funded"].is_boolean() ? j["pool_funded"].get<bool>() : true;
    return e;
}

}  // namespace exchange::custody
