#pragma once

#include <cstdint>
#include <vector>

#include "exchange/custody/season_provider.hpp"

// The league table computed from PUBLIC data only (fixtures + final results) --
// the season-end relegation set comes from here, and bots may use it freely.
// Deliberately a free function over SeasonProvider value types rather than a
// SyntheticWorldSimulator member: it must be computable by anyone from the
// public feed, and its inputs prove it (plan 3.3).
namespace exchange::sim {

struct TableRow {
    custody::Symbol symbol;
    int played = 0;
    int won = 0;
    int drawn = 0;
    int lost = 0;
    int goals_for = 0;
    int goals_against = 0;

    int points() const { return 3 * won + drawn; }
    int goal_difference() const { return goals_for - goals_against; }

    friend bool operator==(const TableRow&, const TableRow&) = default;
};

// Rows sorted by points desc, goal difference desc, goals scored desc, then
// symbol asc -- a fully deterministic ordering (the last tiebreak is arbitrary
// but stable, which is what a reproducible season needs). Non-final results
// are ignored; clubs appearing only in fixtures still get a zeroed row.
std::vector<TableRow> league_table(const std::vector<custody::Fixture>& fixtures,
                                   const std::vector<custody::MatchResult>& results);

}  // namespace exchange::sim
