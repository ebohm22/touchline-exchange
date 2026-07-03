#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/sim/belief_model.hpp"
#include "exchange/sim/random.hpp"
#include "exchange/sim/strategy_policy.hpp"
#include "exchange/sim/valuation_model.hpp"

// The strategy archetypes: a small set of genuinely different
// behavioral models -- value, momentum, reversion, liquidity, fandom, and
// matchup betting -- each a short heuristic rule, deliberately no cleverer
// than it needs to be. Bot fleets of any size are built by
// instantiating these with per-bot randomized parameters, never by
// authoring N bespoke personalities.
namespace exchange::sim {

// --- Fundamentalist: trades toward its own fair value; low turnover ---------
struct FundamentalistParams {
    double conviction = 0.05;        // relative fair/market divergence needed to act
    double requote_tolerance = 0.02; // re-quote when fair drifts this far from a resting order
    exchange::Qty max_order_qty = 20;
};

class FundamentalistPolicy : public StrategyPolicy {
public:
    explicit FundamentalistPolicy(FundamentalistParams params) : params_(params) {}

    std::string_view archetype() const override { return "fundamentalist"; }
    Decision decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                    const AccountView& account, std::mt19937_64& rng) override;

protected:
    // The biased fan reuses the value logic but refuses to part with its clubs.
    virtual bool may_sell(const custody::Symbol&) const { return true; }
    // The short-biased skeptic reuses the same value logic but
    // refuses to buy back (cover) a short in its skeptic clubs -- the mirror
    // image of may_sell, since a fundamentalist can now express "overvalued"
    // as a real short rather than only abstaining.
    virtual bool may_cover(const custody::Symbol&) const { return true; }

private:
    FundamentalistParams params_;
};

// --- Momentum: chases recent tape moves, ignores fair value -----------------
struct MomentumParams {
    double enter_return = 0.03;      // tape move that triggers entry
    exchange::Qty order_qty = 10;
    custody::Shares max_position = 60;
    double chase = 0.01;             // how far through the last price it will pay/hit
    std::int64_t order_ttl_ticks = 2;  // stale-quote cancel horizon
};

class MomentumPolicy : public StrategyPolicy {
public:
    explicit MomentumPolicy(MomentumParams params) : params_(params) {}

    std::string_view archetype() const override { return "momentum"; }
    Decision decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                    const AccountView& account, std::mt19937_64& rng) override;

private:
    MomentumParams params_;
};

// --- Contrarian: fades recent tape moves (the momentum trader's mirror) -----
struct ContrarianParams {
    double fade_return = 0.04;       // tape move it bets will revert
    exchange::Qty order_qty = 8;
    custody::Shares max_position = 60;
    std::int64_t order_ttl_ticks = 3;
};

class ContrarianPolicy : public StrategyPolicy {
public:
    explicit ContrarianPolicy(ContrarianParams params) : params_(params) {}

    std::string_view archetype() const override { return "contrarian"; }
    Decision decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                    const AccountView& account, std::mt19937_64& rng) override;

private:
    ContrarianParams params_;
};

// --- Noise/liquidity: small, weak-conviction orders that keep books alive ---
struct NoiseParams {
    double trade_probability = 0.35;  // chance of acting at all, per tick
    exchange::Qty max_order_qty = 3;
    double max_offset = 0.010;        // price offset around last, relative; may rest or cross
    std::int64_t order_ttl_ticks = 6;
};

class NoisePolicy : public StrategyPolicy {
public:
    explicit NoisePolicy(NoiseParams params) : params_(params) {}

    std::string_view archetype() const override { return "noise"; }
    Decision decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                    const AccountView& account, std::mt19937_64& rng) override;

private:
    NoiseParams params_;
};

// --- Biased fan: a fundamentalist whose beliefs are permanently skewed ------
// The skew itself lives in BeliefParams::bias (evidence-immune); the policy
// adds the behavioral half: a fan never sells the clubs they love. Guaranteed
// persistent disagreement on a few symbols, all season.
class BiasedFanPolicy : public FundamentalistPolicy {
public:
    BiasedFanPolicy(FundamentalistParams params, std::set<custody::Symbol> fan_clubs)
        : FundamentalistPolicy(params), fan_clubs_(std::move(fan_clubs)) {}

    std::string_view archetype() const override { return "biased_fan"; }

protected:
    bool may_sell(const custody::Symbol& symbol) const override { return fan_clubs_.count(symbol) == 0; }

private:
    std::set<custody::Symbol> fan_clubs_;
};

// --- Skeptic: a fundamentalist whose beliefs are permanently, negatively ----
// skewed -- the mirror of the biased fan. The skew lives in BeliefParams::bias
// (negative, evidence-immune, same
// mechanism BiasedFanPolicy uses positively); the policy adds the behavioral
// half: it never covers (buys back) a short in a club it's permanently
// skeptical of, mirroring the fan's "never sells" -- both are guaranteed,
// persistent, one-sided positions all season.
class SkepticPolicy : public FundamentalistPolicy {
public:
    SkepticPolicy(FundamentalistParams params, std::set<custody::Symbol> skeptic_clubs)
        : FundamentalistPolicy(params), skeptic_clubs_(std::move(skeptic_clubs)) {}

    std::string_view archetype() const override { return "skeptic"; }

protected:
    bool may_cover(const custody::Symbol& symbol) const override { return skeptic_clubs_.count(symbol) == 0; }

private:
    std::set<custody::Symbol> skeptic_clubs_;
};

// --- Fixture-aware bettor: pre-match matchup trading, reverted after --------
struct FixtureAwareParams {
    std::int64_t window_s = 3 * 24 * 3600;  // how long before kickoff it positions
    double edge_threshold_elo = 90.0;       // believed edge needed to bet
    exchange::Qty order_qty = 12;
    double aggression = 0.01;               // how far through last it will pay/hit
};

class FixtureAwarePolicy : public StrategyPolicy {
public:
    explicit FixtureAwarePolicy(FixtureAwareParams params) : params_(params) {}

    std::string_view archetype() const override { return "fixture_aware"; }
    Decision decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                    const AccountView& account, std::mt19937_64& rng) override;

private:
    FixtureAwareParams params_;
    // Position baseline captured when a club enters the pre-match window; the
    // policy trades back toward it after the match. std::map: deterministic if ever iterated.
    std::map<custody::Symbol, custody::Shares> baseline_;
    std::set<custody::Symbol> in_window_;
};

// --- Fleet building ----------------------------------------------

// Everything needed to run one bot: identity, its private seed, belief /
// valuation parameters, and its strategy. The transport shell (sim_runner)
// consumes these.
struct BotSpec {
    std::string name;
    std::string archetype;
    std::uint64_t seed = 0;
    BeliefParams belief;
    ValuationParams valuation;
    std::unique_ptr<StrategyPolicy> policy;
};

// The rebalanced population: fewer
// momentum, more of the archetypes that push a price DOWN when it is overvalued
// (fundamentalist -- now two-sided, contrarian, skeptic), and no permanently
// long biased_fan distortion. The default cycle is unchanged, so a the prior behavior
// season reproduces byte for byte; a run opts into this explicitly.
const std::vector<std::string>& balanced_archetype_cycle();

// Builds `count` bots by cycling the archetype set and randomizing every
// bot's parameters from its own SeedTree stream. only_archetype restricts the
// cycle to one archetype (the single-archetype sanity runs of plan 2.5).
// archetype_cycle (non-null, non-empty) overrides the default cycle -- the
// single-variable knob for the population rebalance A/B.
std::vector<BotSpec> make_bot_fleet(std::size_t count, const std::vector<custody::ClubConfig>& clubs,
                                    const SeedTree& seeds,
                                    const std::optional<std::string>& only_archetype = std::nullopt,
                                    const std::vector<std::string>* archetype_cycle = nullptr);

}  // namespace exchange::sim
