#pragma once

#include <string>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/season_provider.hpp"

// Loads the Phase 6 configuration (clubs, dividend formula, season fixtures +
// results) from committed JSON. Config errors are fatal at startup -- these throw
// std::runtime_error on a missing file or malformed content, same fail-fast
// policy as the symbol registry loader.
namespace exchange::custody {

std::vector<ClubConfig> load_clubs(const std::string& path);
DividendFormula load_dividend_formula(const std::string& path);
StaticSeasonProvider load_static_season(const std::string& path);
MarginConfig load_margin_config(const std::string& path);
// The closed-economy knobs. pool_funded_dividends defaults to true
// here (loading the file is the opt-in), overridable by the "pool_funded" key.
EconomyConfig load_economy_config(const std::string& path);

}  // namespace exchange::custody
