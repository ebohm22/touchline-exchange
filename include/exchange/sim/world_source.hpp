#pragma once

#include <cstdint>

#include "exchange/custody/season_provider.hpp"

// The world the season plays out in, behind one interface so the harness can
// be driven by either a synthetic Elo-generated season (the default -- keeps
// every prior test reproducible) or a replay of a REAL season's fixtures and
// results (Phase 13 human play). Both are ordinary custody::SeasonProviders to
// the production stack; the extra total_gameweeks() is what the harness's
// gameweek loop needs and the plain provider interface doesn't carry.
//
// Bots never see anything a SeasonProvider doesn't publish (fixtures + results
// gated by the clock), so a real-season replay is just as belief-isolated as
// the synthetic world: bots price real clubs off last-season points and their
// own disagreement, then react to real results as they land.
namespace exchange::sim {

class WorldSource : public custody::SeasonProvider {
public:
    virtual std::uint32_t total_gameweeks() const = 0;
};

}  // namespace exchange::sim
