#pragma once

#include <cstdint>
#include <map>
#include <random>
#include <string_view>
#include <vector>

#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

// The decision layer of a bot (plan 2.2): compares its own valuations to the
// public market and decides what to trade. This is the ONLY layer where the
// archetypes (plan 2.3) differ. Inputs are strictly (a) public market data
// (the trade tape), (b) the bot's own private valuations, and (c) the bot's
// own account state -- a policy never sees the book's depth, other bots, or
// (transitively, via BeliefModel's own boundary) any ground-truth world state.
namespace exchange::sim {

// One symbol's decision context, assembled by the bot shell each turn.
struct MarketObservation {
    custody::Symbol symbol;
    exchange::Price last_trade = 0;  // public tape; the opening price until the first trade
    exchange::Price fair_value = 0;  // this bot's own ValuationModel output
    double recent_return = 0.0;      // tape return over the harness's lookback window
    // Believed Elo edge over the club's next opponent (home-advantage
    // adjusted, from this bot's own beliefs); 0 when nothing is scheduled.
    double upcoming_edge = 0.0;
    std::int64_t seconds_to_kickoff = -1;  // to the club's next fixture; -1 == none scheduled
};

// A bot's own resting order, as tracked by its shell.
struct OpenOrder {
    exchange::OrderId id = 0;
    custody::Symbol symbol;
    exchange::Side side = exchange::Side::Buy;
    exchange::Price price = 0;
    exchange::Qty remaining = 0;
    std::int64_t placed_tick = 0;
};

// The bot's view of its own account. std::map keys keep any iteration
// deterministic (a reproducibility rule for everything on a decision path).
struct AccountView {
    custody::Cents cash = 0;
    custody::Cents buy_exposure = 0;  // sum of open buys' price*qty, already committed
    std::vector<OpenOrder> open_orders;  // ascending order id
    std::map<custody::Symbol, custody::Shares> positions;
    std::map<custody::Symbol, custody::Shares> open_sell_qty;
    // How many MORE shares beyond current holdings this account
    // could short right now without immediately breaching initial margin
    // (the shell computes this each turn via custody::max_additional_short,
    // mirroring the gateway's own check so a bot doesn't spam rejects).
    // Absent/zero for any symbol reproduces never-short
    // behavior exactly -- this field being empty is the default, not a
    // special case.
    std::map<custody::Symbol, custody::Shares> max_additional_short;

    custody::Cents spendable() const { return cash - buy_exposure; }

    custody::Shares position(const custody::Symbol& symbol) const {
        auto it = positions.find(symbol);
        return it == positions.end() ? 0 : it->second;
    }

    // What a new sell may offer without over-committing: holdings minus what
    // is already resting on the sell side (mirrors the gateway's reservation).
    custody::Shares sellable(const custody::Symbol& symbol) const {
        auto it = open_sell_qty.find(symbol);
        return position(symbol) - (it == open_sell_qty.end() ? 0 : it->second);
    }

    // sellable() plus how much further short this account could go -- the
    // sell-size ceiling. Reduces to sellable() when
    // max_additional_short has no entry for symbol (the default), so any
    // caller/test that never shorts is unaffected.
    custody::Shares sellable_or_shortable(const custody::Symbol& symbol) const {
        auto it = max_additional_short.find(symbol);
        return sellable(symbol) + (it == max_additional_short.end() ? 0 : it->second);
    }
};

struct OrderIntent {
    custody::Symbol symbol;
    exchange::Side side = exchange::Side::Buy;
    exchange::Price limit_price = 0;
    exchange::Qty qty = 0;
};

// What a turn does: cancel some of the bot's own resting orders, then place
// new ones. (The plan's decide() sketch returned only intents; cancels are
// added because real strategies must manage their resting quotes.)
struct Decision {
    std::vector<exchange::OrderId> cancels;
    std::vector<OrderIntent> orders;
};

struct TickContext {
    std::int64_t tick = 0;                 // monotonic decision-round counter
    std::uint32_t gameweek = 0;            // the gameweek this round belongs to
    bool reacting_to_results = false;      // true for the round right after results land
};

class StrategyPolicy {
public:
    virtual ~StrategyPolicy() = default;

    virtual std::string_view archetype() const = 0;

    // observations arrive in a fixed symbol order every turn; rng is this
    // bot's private seeded stream (never a global or unseeded source).
    virtual Decision decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                            const AccountView& account, std::mt19937_64& rng) = 0;
};

}  // namespace exchange::sim
