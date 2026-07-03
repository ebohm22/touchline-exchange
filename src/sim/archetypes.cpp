#include "exchange/sim/archetypes.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace exchange::sim {

namespace {

exchange::Price price_at(exchange::Price last, double relative_offset) {
    const double p = std::round(static_cast<double>(last) * (1.0 + relative_offset));
    return std::max<exchange::Price>(1, static_cast<exchange::Price>(p));
}

// Shrink a buy to what the account can actually pay for at `price`; 0 == skip.
exchange::Qty affordable_qty(const AccountView& account, exchange::Price price, exchange::Qty wanted) {
    if (price <= 0 || wanted <= 0) return 0;
    const custody::Cents spendable = account.spendable();
    if (spendable <= 0) return 0;
    return std::min<exchange::Qty>(wanted, spendable / price);
}

// Cancel this bot's open orders that outlived their ttl (momentum/noise
// styles re-cycle their quotes rather than leaving stale ones around).
void cancel_stale(const TickContext& ctx, const AccountView& account, std::int64_t ttl_ticks,
                  Decision& decision) {
    for (const auto& order : account.open_orders) {
        if (ctx.tick - order.placed_tick >= ttl_ticks) decision.cancels.push_back(order.id);
    }
}

}  // namespace

// --- Fundamentalist ----------------------------------------------------------

Decision FundamentalistPolicy::decide(const TickContext& ctx,
                                      const std::vector<MarketObservation>& observations,
                                      const AccountView& account, std::mt19937_64& rng) {
    (void)ctx;
    (void)rng;
    Decision decision;
    for (const auto& obs : observations) {
        if (obs.last_trade <= 0 || obs.fair_value <= 0) continue;

        const double divergence = static_cast<double>(obs.fair_value - obs.last_trade) /
                                  static_cast<double>(obs.last_trade);

        // Manage the standing quote on this symbol first: keep it if it still
        // reflects the current fair value, cancel-and-replace if fair drifted.
        bool has_live_quote = false;
        for (const auto& order : account.open_orders) {
            if (order.symbol != obs.symbol) continue;
            const double drift = std::abs(static_cast<double>(order.price - obs.fair_value)) /
                                 static_cast<double>(obs.fair_value);
            if (drift > params_.requote_tolerance) {
                decision.cancels.push_back(order.id);
            } else {
                has_live_quote = true;
            }
        }
        if (has_live_quote) continue;  // low turnover: one live quote per symbol

        // Conviction-scaled size, capped; the limit price is the fair value
        // itself -- willing to trade up to (down to) what it thinks it's worth,
        // resting there as liquidity when nothing crosses.
        const double strength = std::abs(divergence) / params_.conviction;
        if (strength < 1.0) continue;
        const auto scaled =
            static_cast<exchange::Qty>(static_cast<double>(params_.max_order_qty) * std::min(1.0, strength / 2.0));
        const exchange::Qty wanted = std::max<exchange::Qty>(1, scaled);

        if (divergence > 0) {
            // Buying back a short counts as "covering" -- the skeptic archetype
            // refuses this for its skeptic clubs (a permanent, one-sided short
            // view), mirroring the biased fan's refusal to sell.
            if (account.position(obs.symbol) < 0 && !may_cover(obs.symbol)) continue;
            const exchange::Qty qty = affordable_qty(account, obs.fair_value, wanted);
            if (qty > 0) {
                decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Buy, obs.fair_value, qty});
            }
        } else if (may_sell(obs.symbol)) {
            const exchange::Qty qty = std::min<exchange::Qty>(wanted, account.sellable_or_shortable(obs.symbol));
            if (qty > 0) {
                decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Sell, obs.fair_value, qty});
            }
        }
    }
    return decision;
}

// --- Momentum ----------------------------------------------------------------

Decision MomentumPolicy::decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                                const AccountView& account, std::mt19937_64& rng) {
    (void)rng;
    Decision decision;
    cancel_stale(ctx, account, params_.order_ttl_ticks, decision);
    for (const auto& obs : observations) {
        if (obs.last_trade <= 0) continue;
        if (obs.recent_return >= params_.enter_return && account.position(obs.symbol) < params_.max_position) {
            // Rising tape: chase it, paying up to slightly through the last print.
            const exchange::Price price = price_at(obs.last_trade, params_.chase);
            const exchange::Qty qty = affordable_qty(account, price, params_.order_qty);
            if (qty > 0) decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Buy, price, qty});
        } else if (obs.recent_return <= -params_.enter_return) {
            // Falling tape: get out fast, hitting bids slightly below the last print.
            // (Momentum stays long-only-or-flat; shorting extends to the
            // fundamentalist, contrarian, and the new skeptic archetype
            // specifically, not to every archetype.)
            const exchange::Qty qty = std::min<exchange::Qty>(params_.order_qty, account.sellable(obs.symbol));
            if (qty > 0) {
                decision.orders.push_back(
                    OrderIntent{obs.symbol, exchange::Side::Sell, price_at(obs.last_trade, -params_.chase), qty});
            }
        }
    }
    return decision;
}

// --- Contrarian ----------------------------------------------------------------

Decision ContrarianPolicy::decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                                  const AccountView& account, std::mt19937_64& rng) {
    (void)rng;
    Decision decision;
    cancel_stale(ctx, account, params_.order_ttl_ticks, decision);
    for (const auto& obs : observations) {
        if (obs.last_trade <= 0) continue;
        if (obs.recent_return <= -params_.fade_return &&
            account.position(obs.symbol) < params_.max_position) {
            // Big drop: bet on reversion, standing at the last print.
            const exchange::Qty qty = affordable_qty(account, obs.last_trade, params_.order_qty);
            if (qty > 0) {
                decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Buy, obs.last_trade, qty});
            }
        } else if (obs.recent_return >= params_.fade_return) {
            // Big rally: sell into the strength, real conviction now real shorting.
            const exchange::Qty qty =
                std::min<exchange::Qty>(params_.order_qty, account.sellable_or_shortable(obs.symbol));
            if (qty > 0) {
                decision.orders.push_back(
                    OrderIntent{obs.symbol, exchange::Side::Sell, obs.last_trade, qty});
            }
        }
    }
    return decision;
}

// --- Noise/liquidity -----------------------------------------------------------

Decision NoisePolicy::decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                             const AccountView& account, std::mt19937_64& rng) {
    Decision decision;
    cancel_stale(ctx, account, params_.order_ttl_ticks, decision);
    if (observations.empty()) return decision;

    std::bernoulli_distribution act(params_.trade_probability);
    if (!act(rng)) return decision;

    std::uniform_int_distribution<std::size_t> pick_symbol(0, observations.size() - 1);
    const MarketObservation& obs = observations[pick_symbol(rng)];
    if (obs.last_trade <= 0) return decision;

    // Weak conviction: a small order at a small random offset around the last
    // print -- sometimes crossing (a trade), sometimes resting (a quote that
    // keeps the book alive between news).
    std::uniform_real_distribution<double> offset(-params_.max_offset, params_.max_offset);
    std::uniform_int_distribution<exchange::Qty> size(1, params_.max_order_qty);
    const exchange::Price price = price_at(obs.last_trade, offset(rng));
    const exchange::Qty wanted = size(rng);

    std::bernoulli_distribution coin(0.5);
    const bool can_sell = account.sellable(obs.symbol) > 0;
    if (can_sell && coin(rng)) {
        const exchange::Qty qty = std::min<exchange::Qty>(wanted, account.sellable(obs.symbol));
        decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Sell, price, qty});
    } else {
        const exchange::Qty qty = affordable_qty(account, price, wanted);
        if (qty > 0) decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Buy, price, qty});
    }
    return decision;
}

// --- Fixture-aware bettor --------------------------------------------------------

Decision FixtureAwarePolicy::decide(const TickContext& ctx, const std::vector<MarketObservation>& observations,
                                    const AccountView& account, std::mt19937_64& rng) {
    (void)ctx;
    (void)rng;
    Decision decision;
    for (const auto& obs : observations) {
        if (obs.last_trade <= 0) continue;
        const bool in_window = obs.seconds_to_kickoff >= 0 && obs.seconds_to_kickoff <= params_.window_s;

        if (in_window && in_window_.count(obs.symbol) == 0) {
            // Entering the pre-match window: record the baseline, then bet the
            // matchup if this bot believes the edge is strong enough.
            in_window_.insert(obs.symbol);
            baseline_[obs.symbol] = account.position(obs.symbol);
            if (obs.upcoming_edge >= params_.edge_threshold_elo) {
                const exchange::Price price = price_at(obs.last_trade, params_.aggression);
                const exchange::Qty qty = affordable_qty(account, price, params_.order_qty);
                if (qty > 0) decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Buy, price, qty});
            } else if (obs.upcoming_edge <= -params_.edge_threshold_elo) {
                const exchange::Qty qty =
                    std::min<exchange::Qty>(params_.order_qty, account.sellable(obs.symbol));
                if (qty > 0) {
                    decision.orders.push_back(
                        OrderIntent{obs.symbol, exchange::Side::Sell, price_at(obs.last_trade, -params_.aggression), qty});
                }
            }
        } else if (!in_window && in_window_.count(obs.symbol) != 0) {
            // The match has passed: revert to the baseline view.
            in_window_.erase(obs.symbol);
            const custody::Shares diff = account.position(obs.symbol) - baseline_[obs.symbol];
            if (diff > 0) {
                const exchange::Qty qty = std::min<exchange::Qty>(diff, account.sellable(obs.symbol));
                if (qty > 0) {
                    decision.orders.push_back(
                        OrderIntent{obs.symbol, exchange::Side::Sell, price_at(obs.last_trade, -params_.aggression), qty});
                }
            } else if (diff < 0) {
                const exchange::Price price = price_at(obs.last_trade, params_.aggression);
                const exchange::Qty qty = affordable_qty(account, price, -diff);
                if (qty > 0) decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Buy, price, qty});
            }
        }
    }
    return decision;
}

// --- Fleet building ------------------------------------------------------------

namespace {

double uniform(std::mt19937_64& rng, double lo, double hi) {
    std::uniform_real_distribution<double> dist(lo, hi);
    return dist(rng);
}

std::int64_t uniform_i(std::mt19937_64& rng, std::int64_t lo, std::int64_t hi) {
    std::uniform_int_distribution<std::int64_t> dist(lo, hi);
    return dist(rng);
}

BeliefParams random_belief(std::mt19937_64& rng) {
    BeliefParams p;
    p.initial_noise_sigma = uniform(rng, 30.0, 70.0);
    p.update_k = uniform(rng, 14.0, 34.0);
    // Small relative to the Elo contraction from shared results: bots reading
    // the same headlines genuinely converge over a season, rather than having fresh
    // disagreement re-injected faster than evidence can retire it.
    p.update_noise_sigma = uniform(rng, 1.0, 4.0);
    return p;
}

ValuationParams random_valuation(std::mt19937_64& rng) {
    ValuationParams p;
    p.optimism = uniform(rng, 0.96, 1.04);
    p.market_anchor = uniform(rng, 0.0, 0.35);
    p.dividend_horizon_gameweeks = static_cast<std::uint32_t>(uniform_i(rng, 2, 7));
    return p;
}

FundamentalistParams random_fundamentalist(std::mt19937_64& rng) {
    FundamentalistParams p;
    p.conviction = uniform(rng, 0.04, 0.09);
    p.requote_tolerance = uniform(rng, 0.015, 0.03);
    p.max_order_qty = uniform_i(rng, 6, 12);
    return p;
}

}  // namespace

const std::vector<std::string>& balanced_archetype_cycle() {
    // Weighted toward the price-discovering / downward-pressure archetypes: of
    // every 10 bots, 3 fundamentalist + 2 contrarian + 2 skeptic (the ones that
    // sell/short an overvalued club), 1 momentum, 1 noise, 1 fixture_aware --
    // and no biased_fan (a permanently-long distortion that only adds to the
    // only-up pressure this phase is trying to break).
    static const std::vector<std::string> kBalanced = {
        "fundamentalist", "contrarian", "skeptic",     "fundamentalist", "momentum",
        "contrarian",     "skeptic",    "fundamentalist", "noise",       "fixture_aware"};
    return kBalanced;
}

std::vector<BotSpec> make_bot_fleet(std::size_t count, const std::vector<custody::ClubConfig>& clubs,
                                    const SeedTree& seeds,
                                    const std::optional<std::string>& only_archetype,
                                    const std::vector<std::string>* archetype_cycle) {
    static const std::vector<std::string> kCycle = {"fundamentalist", "noise",       "momentum",   "contrarian",
                                                    "biased_fan",     "fixture_aware", "skeptic"};
    const std::vector<std::string>& cycle =
        (archetype_cycle != nullptr && !archetype_cycle->empty()) ? *archetype_cycle : kCycle;
    std::vector<BotSpec> fleet;
    std::map<std::string, int> counters;

    for (std::size_t i = 0; i < count; ++i) {
        const std::string archetype = only_archetype.value_or(cycle[i % cycle.size()]);
        BotSpec spec;
        spec.seed = seeds.bot(i);
        spec.archetype = archetype;
        spec.name = archetype + "_" + std::to_string(++counters[archetype]);

        // A dedicated parameter stream so drawing bot k's parameters never
        // perturbs the belief/policy streams derived from the same seed.
        std::mt19937_64 rng(splitmix64(spec.seed ^ 0x9A7A'AE7E'9A7A'AE7Eull));
        spec.belief = random_belief(rng);
        spec.valuation = random_valuation(rng);

        if (archetype == "fundamentalist") {
            // Fundamentalists lean meaningfully on the traded price. This is
            // what makes a fundamentalists-only market go quiet once sorted,
            // while diverse fleets keep re-opening gaps.
            spec.valuation.market_anchor = uniform(rng, 0.25, 0.50);
            spec.policy = std::make_unique<FundamentalistPolicy>(random_fundamentalist(rng));
        } else if (archetype == "noise") {
            NoiseParams p;
            p.trade_probability = uniform(rng, 0.50, 0.80);
            p.max_order_qty = uniform_i(rng, 2, 6);
            p.max_offset = uniform(rng, 0.005, 0.020);
            p.order_ttl_ticks = uniform_i(rng, 3, 6);
            spec.policy = std::make_unique<NoisePolicy>(p);
        } else if (archetype == "momentum") {
            MomentumParams p;
            p.enter_return = uniform(rng, 0.008, 0.020);  // post-result repricings must trip it
            p.order_qty = uniform_i(rng, 8, 16);
            p.max_position = uniform_i(rng, 40, 90);
            p.chase = uniform(rng, 0.005, 0.015);
            p.order_ttl_ticks = uniform_i(rng, 2, 4);
            spec.policy = std::make_unique<MomentumPolicy>(p);
        } else if (archetype == "contrarian") {
            ContrarianParams p;
            p.fade_return = uniform(rng, 0.015, 0.035);
            p.order_qty = uniform_i(rng, 6, 14);
            p.max_position = uniform_i(rng, 40, 90);
            p.order_ttl_ticks = uniform_i(rng, 2, 4);
            spec.policy = std::make_unique<ContrarianPolicy>(p);
        } else if (archetype == "biased_fan") {
            // Fan clubs: one or two, drawn from the listing; the permanent
            // overvaluation lives in the belief bias (evidence never fixes it),
            // the never-sell rule in the policy.
            std::set<custody::Symbol> fan_clubs;
            const auto n_fan = static_cast<std::size_t>(uniform_i(rng, 1, 2));
            while (fan_clubs.size() < std::min(n_fan, clubs.size())) {
                fan_clubs.insert(clubs[static_cast<std::size_t>(
                                           uniform_i(rng, 0, static_cast<std::int64_t>(clubs.size()) - 1))]
                                     .symbol);
            }
            for (const auto& club : fan_clubs) spec.belief.bias[club] = uniform(rng, 100.0, 220.0);
            spec.valuation.market_anchor = uniform(rng, 0.15, 0.35);
            FundamentalistParams p = random_fundamentalist(rng);
            p.conviction = uniform(rng, 0.025, 0.05);  // fans act on thinner edges
            spec.policy = std::make_unique<BiasedFanPolicy>(p, std::move(fan_clubs));
        } else if (archetype == "fixture_aware") {
            FixtureAwareParams p;
            p.window_s = uniform_i(rng, 2, 4) * 24 * 3600;
            p.edge_threshold_elo = uniform(rng, 50.0, 100.0);
            p.order_qty = uniform_i(rng, 10, 18);
            p.aggression = uniform(rng, 0.005, 0.015);
            spec.policy = std::make_unique<FixtureAwarePolicy>(p);
        } else {  // skeptic
            // Mirror of biased_fan: one or two skeptic clubs, permanently
            // undervalued (negative bias, evidence never fixes it) with a
            // never-cover-the-short policy rule.
            std::set<custody::Symbol> skeptic_clubs;
            const auto n_skeptic = static_cast<std::size_t>(uniform_i(rng, 1, 2));
            while (skeptic_clubs.size() < std::min(n_skeptic, clubs.size())) {
                skeptic_clubs.insert(clubs[static_cast<std::size_t>(
                                              uniform_i(rng, 0, static_cast<std::int64_t>(clubs.size()) - 1))]
                                        .symbol);
            }
            for (const auto& club : skeptic_clubs) spec.belief.bias[club] = -uniform(rng, 100.0, 220.0);
            spec.valuation.market_anchor = uniform(rng, 0.15, 0.35);
            FundamentalistParams p = random_fundamentalist(rng);
            p.conviction = uniform(rng, 0.025, 0.05);  // skeptics act on thinner edges, like fans
            spec.policy = std::make_unique<SkepticPolicy>(p, std::move(skeptic_clubs));
        }
        fleet.push_back(std::move(spec));
    }
    return fleet;
}

}  // namespace exchange::sim
