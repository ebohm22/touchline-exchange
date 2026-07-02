#include "exchange/sim/league_table.hpp"

#include <algorithm>
#include <map>
#include <unordered_map>

namespace exchange::sim {

std::vector<TableRow> league_table(const std::vector<custody::Fixture>& fixtures,
                                   const std::vector<custody::MatchResult>& results) {
    // std::map keys the intermediate rows so the pre-sort order is already
    // deterministic regardless of input order.
    std::map<custody::Symbol, TableRow> rows;
    std::unordered_map<std::uint64_t, const custody::Fixture*> fixture_by_id;
    for (const auto& f : fixtures) {
        fixture_by_id[f.fixture_id] = &f;
        rows.try_emplace(f.home, TableRow{f.home, 0, 0, 0, 0, 0, 0});
        rows.try_emplace(f.away, TableRow{f.away, 0, 0, 0, 0, 0, 0});
    }

    for (const auto& r : results) {
        if (!r.final) continue;
        auto it = fixture_by_id.find(r.fixture_id);
        if (it == fixture_by_id.end()) continue;
        const custody::Fixture& f = *it->second;

        TableRow& home = rows[f.home];
        TableRow& away = rows[f.away];
        home.played += 1;
        away.played += 1;
        home.goals_for += r.home_goals;
        home.goals_against += r.away_goals;
        away.goals_for += r.away_goals;
        away.goals_against += r.home_goals;
        if (r.home_goals > r.away_goals) {
            home.won += 1;
            away.lost += 1;
        } else if (r.home_goals < r.away_goals) {
            away.won += 1;
            home.lost += 1;
        } else {
            home.drawn += 1;
            away.drawn += 1;
        }
    }

    std::vector<TableRow> table;
    table.reserve(rows.size());
    for (auto& [symbol, row] : rows) table.push_back(row);
    std::sort(table.begin(), table.end(), [](const TableRow& a, const TableRow& b) {
        if (a.points() != b.points()) return a.points() > b.points();
        if (a.goal_difference() != b.goal_difference()) return a.goal_difference() > b.goal_difference();
        if (a.goals_for != b.goals_for) return a.goals_for > b.goals_for;
        return a.symbol < b.symbol;
    });
    return table;
}

}  // namespace exchange::sim
