#include "exchange/sim/season_simulator.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "exchange/custody/listing_book.hpp"
#include "exchange/observer/season_event.hpp"
#include "exchange/sim/real_world.hpp"

namespace exchange::sim {

namespace {

// Distinct stream tags so a bot's policy randomness never aliases its belief
// noise or its parameter draw (all derive from the same bot seed).
constexpr std::uint64_t kPolicyStream = 0x70'11'C7'00'70'11'C7'00ull;

// The scheduler pays out at last kickoff + 2h (match) + 24h (delay). The
// harness only needs to advance PAST that instant; one extra hour of margin
// keeps it robust without duplicating the scheduler's private constants.
constexpr std::int64_t kPastPayoutOffsetS = 27 * 3600;

std::string side_name(exchange::Side side) { return side == exchange::Side::Buy ? "buy" : "sell"; }

// A distinct seed stream for the cash-distribution draws, so choosing a
// log-normal distribution never perturbs the world/bot streams (same discipline
// as the policy stream tag).
constexpr std::uint64_t kCashStream = 0xCA'54'D1'57'CA'54'D1'57ull;

// Pearson correlation of two equal-length series (0 if fewer than 2 points or a
// flat axis) -- the MM directional-exposure metric.
double pearson(const std::vector<double>& xs, const std::vector<double>& ys) {
    const std::size_t n = xs.size();
    if (n < 2 || ys.size() != n) return 0.0;
    double mx = 0.0, my = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        mx += xs[i];
        my += ys[i];
    }
    mx /= static_cast<double>(n);
    my /= static_cast<double>(n);
    double cov = 0.0, vx = 0.0, vy = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dx = xs[i] - mx;
        const double dy = ys[i] - my;
        cov += dx * dy;
        vx += dx * dx;
        vy += dy * dy;
    }
    if (vx <= 0.0 || vy <= 0.0) return 0.0;
    return cov / std::sqrt(vx * vy);
}

// Float sizing (applied to the whole config up front, so the harness's shadow
// books and the real Application agree on share_divisor): recompute it so total
// opening market cap is on the order of what the bot fleet can actually deploy.
// Done before anything reads listing.share_divisor -- and before cash
// distribution, so the two aren't circular (float uses the base starting cash;
// cash distribution then uses the resulting market cap).
SeasonConfig apply_float_sizing(SeasonConfig config) {
    if (config.float_capital_multiple > 0.0 && config.bot_count > 0) {
        const double aggregate_capital = static_cast<double>(config.bot_count) *
                                         static_cast<double>(config.listing.starting_cash) *
                                         config.equity_allocation_fraction;
        const auto target_market_cap =
            static_cast<custody::Cents>(config.float_capital_multiple * aggregate_capital);
        config.listing.share_divisor =
            custody::recommend_share_divisor(config.clubs, config.listing, target_market_cap);
    }
    return config;
}

server::app::ApplicationConfig make_app_config(const SeasonConfig& config) {
    server::app::ApplicationConfig app;
    app.server.port = 0;                // all OS-assigned: parallel test runs never collide
    app.server.market_data_port = 0;
    app.server.order_entry_ws_port = 0;
    app.server.io_thread_count = config.io_threads;
    app.db_path = config.db_path;
    app.clubs = config.clubs;
    app.listing = config.listing;
    app.dividend_formula = config.dividend_formula;
    app.margin = config.margin;
    app.economy = config.economy;

    // cash distribution. Both knobs default off, leaving the
    // uniform listing.starting_cash untouched -- so a season without them
    // reproduces byte for byte.
    if (config.broker_cash_market_cap_fraction > 0.0 && config.bot_count > 0) {
        // Aggregate broker cash = fraction x opening market cap, split evenly for
        // the per-broker average -- targeting the "more dollars than share supply"
        // imbalance directly rather than shrinking everyone by a round number.
        custody::Cents market_cap = 0;
        for (const auto& club : config.clubs) {
            market_cap += custody::notional_cents(custody::opening_price(club, config.listing),
                                                  custody::total_shares(club, config.listing));
        }
        const double total_broker_cash = config.broker_cash_market_cap_fraction *
                                         static_cast<double>(market_cap);
        const auto avg = static_cast<custody::Cents>(
            std::llround(total_broker_cash / static_cast<double>(config.bot_count)));
        app.listing.starting_cash = std::max<custody::Cents>(1, avg);
    }
    if (config.cash_lognormal_sigma > 0.0 && config.bot_count > 0) {
        // A bounded, always-positive per-broker draw centered so its MEAN is the
        // (uniform) average above: exp(sigma*Z - sigma^2/2) has mean 1. Only the
        // bots get a schedule; the MM (signing up after them) keeps the uniform
        // amount, so its seeded inventory purchase is unchanged.
        const double avg = static_cast<double>(app.listing.starting_cash);
        const double sigma = config.cash_lognormal_sigma;
        std::mt19937_64 rng(splitmix64(config.seed ^ kCashStream));
        std::normal_distribution<double> z(0.0, 1.0);
        app.broker_cash_schedule.reserve(config.bot_count);
        for (std::size_t i = 0; i < config.bot_count; ++i) {
            const double draw = avg * std::exp(sigma * z(rng) - 0.5 * sigma * sigma);
            app.broker_cash_schedule.push_back(
                std::max<custody::Cents>(1, static_cast<custody::Cents>(std::llround(draw))));
        }
    }
    return app;
}

// The season clock starts comfortably before gameweek 1's first trading day.
std::int64_t season_start(const SeasonConfig& config) {
    return config.world.first_kickoff_epoch_s -
           (static_cast<std::int64_t>(config.pre_match_trading_days) + 1) * 86'400;
}

}  // namespace

std::unique_ptr<WorldSource> SeasonSimulator::make_world(const SeasonConfig& config, std::uint64_t seed,
                                                        std::function<std::int64_t()> now) {
    // Real-season replay when fixtures were supplied; otherwise the synthetic
    // Elo world. Both are WorldSources the Application consumes as a plain
    // SeasonProvider, so nothing downstream can tell which is running.
    if (!config.real_fixtures.empty()) {
        return std::make_unique<RealWorldProvider>(config.real_fixtures, config.real_results, config.world,
                                                   std::move(now));
    }
    return std::make_unique<SyntheticWorldSimulator>(config.clubs, seed, config.world, std::move(now));
}

SeasonSimulator::SeasonSimulator(SeasonConfig config)
    : config_(apply_float_sizing(std::move(config))),
      seeds_(config_.seed),
      clock_(season_start(config_)),
      world_(make_world(config_, seeds_.world(), clock_.fn())),
      app_(make_app_config(config_), *world_, clock_.fn()) {
    fixtures_ = world_->fixtures();

    // Seed the shadow books and the tape with the listing itself: the house's
    // full IPO inventory rests at the opening price (wire id learned from the
    // first fill against it), and the tape starts at the opening price -- the
    // exact state the real Application just built.
    for (const auto& club : config_.clubs) {
        const custody::Shares shares = custody::total_shares(club, config_.listing);
        const exchange::Price open = custody::opening_price(club, config_.listing);
        books_[club.symbol].rest(/*id=*/0, kHouseOwner, exchange::Side::Sell, open, shares);
        last_trade_[club.symbol] = open;
        house_ask_price_[club.symbol] = open;
        tape_history_[club.symbol] = {};
    }
}

void SeasonSimulator::connect_and_sign_up_bots(unsigned short port) {
    const std::vector<std::string>* cycle =
        config_.archetype_cycle.empty() ? nullptr : &config_.archetype_cycle;
    std::vector<BotSpec> fleet =
        make_bot_fleet(config_.bot_count, config_.clubs, seeds_, config_.only_archetype, cycle);
    bots_.reserve(fleet.size());
    for (auto& spec : fleet) {
        Bot bot{
            /*spec=*/{},
            BeliefModel(config_.clubs, spec.belief, spec.seed),
            ValuationModel(config_.listing, config_.dividend_formula, spec.valuation),
            std::mt19937_64(splitmix64(spec.seed ^ kPolicyStream)),
            std::make_unique<GatewayBotClient>(client_io_, port),
            custody::NO_ACCOUNT,
            /*cash=*/0,
            {},
            {},
        };
        bot.spec = std::move(spec);
        bot.client->send({{"type", "signup"}, {"broker_name", bot.spec.name}});
        nlohmann::json welcome = bot.client->expect("welcome", "signing up " + bot.spec.name);
        bot.account_id = welcome.at("account_id").get<custody::AccountId>();
        bot.cash = welcome.at("starting_cash").get<custody::Cents>();
        if (config_.recording != nullptr) {
            config_.recording->append(observer::account_created_event(
                clock_.now(), bot.account_id, bot.spec.name, bot.cash, /*is_house=*/false));
        }
        bots_.push_back(std::move(bot));
    }
}

// --- recording hooks -----------------------------------------------------
//
// Every append happens on this (orchestrator) thread, at an observation point
// the lock-step protocol has already VERIFIED against the real stack: fills
// were read off the real sockets and matched to the shadow books, dividends
// passed the independent oracle, portfolio round trips fenced the attribution.
// Single deterministic producer -> the recording (and its JSONL file) is
// byte-for-byte reproducible from the seed, like the season report itself.

void SeasonSimulator::record_initial_events() {
    if (config_.recording == nullptr) return;
    // Initial conditions AS events: the house's existence, then each club's
    // issuance at its opening price -- exactly the state the Application
    // built at construction (same listing math, same order).
    config_.recording->append(observer::account_created_event(
        clock_.now(), custody::HOUSE_ACCOUNT, "House", /*starting_cash=*/0, /*is_house=*/true));
    for (const auto& club : config_.clubs) {
        config_.recording->append(observer::listing_event(
            clock_.now(), club.symbol, club.full_name, custody::total_shares(club, config_.listing),
            custody::opening_price(club, config_.listing)));
    }
}

custody::AccountId SeasonSimulator::account_of_owner(int shadow_owner) const {
    if (shadow_owner == kHouseOwner) return custody::HOUSE_ACCOUNT;
    if (shadow_owner == kMarketMakerOwner) return mm_ ? mm_->account_id : custody::NO_ACCOUNT;
    if (is_human_owner(shadow_owner)) return humans_.at(human_index_of(shadow_owner)).account_id;
    // A liquidation order's resting window never outlives the single action
    // that placed it (liquidation_execute_order cancels any remainder before
    // returning), so no OTHER participant should ever cross it -- this branch
    // exists purely so that invariant violation is attributable, not silently
    // folded into "house".
    if (shadow_owner == kLiquidatorOwner) return custody::LIQUIDATOR_ACCOUNT;
    return bots_.at(static_cast<std::size_t>(shadow_owner)).account_id;
}

void SeasonSimulator::capture_ledger_truth(std::uint32_t gameweek, bool after_relegation) {
    if (config_.ledger_truths == nullptr || config_.recording == nullptr) return;
    LedgerTruth truth;
    truth.gameweek = gameweek;
    truth.after_relegation = after_relegation;
    truth.sequence = config_.recording->latest_sequence();
    truth.leaderboard = app_.season_controller().leaderboard(app_.price_cache());
    truth.positions = app_.ledger().all_nonzero_positions();
    std::sort(truth.positions.begin(), truth.positions.end(),
              [](const custody::Position& a, const custody::Position& b) {
                  if (a.account != b.account) return a.account < b.account;
                  return a.symbol < b.symbol;
              });
    truth.cash.emplace_back(custody::HOUSE_ACCOUNT, app_.ledger().cash(custody::HOUSE_ACCOUNT));
    for (const Bot& bot : bots_) {
        truth.cash.emplace_back(bot.account_id, app_.ledger().cash(bot.account_id));
    }
    if (mm_) truth.cash.emplace_back(mm_->account_id, app_.ledger().cash(mm_->account_id));
    for (const HumanParticipant& human : humans_) {
        truth.cash.emplace_back(human.account_id, app_.ledger().cash(human.account_id));
    }
    config_.ledger_truths->push_back(std::move(truth));
}

// --- per-bot views -----------------------------------------------------------

std::vector<MarketObservation> SeasonSimulator::build_observations(const Bot& bot,
                                                                   std::uint32_t gameweek) const {
    // Iterates the configured club list -- a FIXED order, never a hash map --
    // so every bot sees the same symbols in the same sequence every turn.
    const std::uint32_t last_gw =
        config_.max_gameweeks == 0 ? world_->total_gameweeks()
                                   : std::min(config_.max_gameweeks, world_->total_gameweeks());
    const std::int64_t now = clock_.now();

    std::vector<MarketObservation> observations;
    observations.reserve(config_.clubs.size());
    for (const auto& club : config_.clubs) {
        MarketObservation obs;
        obs.symbol = club.symbol;
        obs.last_trade = last_trade_.at(club.symbol);

        // A share bought before this gameweek's lock still earns its payout; a
        // share bought in the post-result reaction window has missed it.
        const bool pre_lock = now < kickoff_of(gameweek) - 3'600;
        const std::uint32_t remaining = last_gw - gameweek + (pre_lock ? 1 : 0);
        obs.fair_value = bot.valuation.fair_value(club.symbol, bot.beliefs, remaining, obs.last_trade);

        const auto& tape = tape_history_.at(club.symbol);
        if (!tape.empty() && tape.front() > 0) {
            obs.recent_return = static_cast<double>(obs.last_trade - tape.front()) /
                                static_cast<double>(tape.front());
        }

        for (const auto& fixture : fixtures_) {
            if (fixture.kickoff_epoch_s < now) continue;
            const bool home = fixture.home == club.symbol;
            if (!home && fixture.away != club.symbol) continue;
            obs.seconds_to_kickoff = fixture.kickoff_epoch_s - now;
            const custody::Symbol& opponent = home ? fixture.away : fixture.home;
            const double own = bot.beliefs.estimated_strength(club.symbol) + (home ? kHomeAdvantageElo : 0.0);
            const double theirs =
                bot.beliefs.estimated_strength(opponent) + (home ? 0.0 : kHomeAdvantageElo);
            obs.upcoming_edge = own - theirs;
            break;
        }
        observations.push_back(std::move(obs));
    }
    return observations;
}

AccountView SeasonSimulator::build_account_view(const Bot& bot) const {
    AccountView view;
    view.cash = bot.cash;
    view.positions = bot.positions;
    for (const auto& [id, order] : bot.open_orders) {  // std::map: ascending id
        view.open_orders.push_back(order);
        if (order.side == exchange::Side::Buy) {
            view.buy_exposure += custody::notional_cents(order.price, order.remaining);
        } else {
            view.open_sell_qty[order.symbol] += order.remaining;
        }
    }
    // How much further short this account could go on each club
    // without immediately breaching initial margin -- computed from the REAL
    // ledger (not the harness's own tracked view), same formula the gateway's
    // own try_reserve_sell uses, so the bot doesn't spam margin-rejected
    // orders. Absent entirely when margin isn't
    // configured, reproducing never-short behavior exactly.
    if (config_.margin) {
        for (const auto& club : config_.clubs) {
            view.max_additional_short[club.symbol] = custody::max_additional_short(
                app_.ledger(), app_.price_cache(), bot.account_id, club.symbol, *config_.margin);
        }
    }
    return view;
}

// --- the lock-step turn protocol ----------------------------------------------

void SeasonSimulator::trading_round(std::uint32_t gameweek, bool reacting_to_results) {
    ++tick_counter_;
    for (auto& [symbol, tape] : tape_history_) {
        tape.push_back(last_trade_.at(symbol));
        while (tape.size() > static_cast<std::size_t>(config_.tape_lookback_rounds) + 1) {
            tape.pop_front();
        }
    }
    TickContext ctx;
    ctx.tick = tick_counter_;
    ctx.gameweek = gameweek;
    ctx.reacting_to_results = reacting_to_results;

    // The market maker re-quotes every symbol at the top of the round
    // (its heartbeat -- catches clock/window changes since the last round),
    // then reacts to each bot turn on exactly the books that turn touched. It
    // is just another lock-step participant: one action in flight at a time,
    // every socket read an exact count, so determinism is untouched.
    if (mm_) {
        mm_->engine->begin_round(gameweek);
        std::vector<custody::Symbol> all;
        all.reserve(config_.clubs.size());
        for (const auto& club : config_.clubs) all.push_back(club.symbol);
        mm_turn(all);
    }

    for (std::size_t i = 0; i < bots_.size(); ++i) {
        const std::vector<custody::Symbol> touched = take_turn(i, ctx);
        if (mm_ && !touched.empty()) mm_turn(touched);
        // Presentation-only pacing for live dashboard viewing: the turn (and
        // every read it owed) is already complete, so this sleep synchronizes
        // nothing -- it just spaces the season out in wall time.
        if (config_.pace_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(config_.pace_ms));
        }
    }

    // Liquidity snapshot of the settled book at this round's end:
    // one observation per symbol, accumulated across every round so the season
    // metrics reflect the MM's active quoting, not just the post-result close.
    if (current_stats_ != nullptr) {
        for (const auto& [symbol, book] : books_) {
            const exchange::Price bid = book.best_bid();
            const exchange::Price ask = book.best_ask();
            if (bid > 0 && ask > 0) {
                current_stats_->two_sided_books += 1;
                current_stats_->spread_ticks_sum += ask - bid;
            } else {
                current_stats_->one_sided_books += 1;
            }
        }
    }

    // A natural lock-step boundary -- every bot/MM turn this round
    // is fully settled, so any margin breach a fill or price tick triggered
    // above is safe to act on now (never interleaved mid-turn).
    process_liquidations();
}

std::vector<custody::Symbol> SeasonSimulator::take_turn(std::size_t bot_index, const TickContext& ctx) {
    Bot& bot = bots_[bot_index];
    // The insolvency floor: a defined terminal state -- trading
    // disabled, not an undefined one. The gateway would reject any order
    // anyway ("account_insolvent"), which execute_order treats as a fatal
    // shell defect, so the harness must not even attempt one.
    if (app_.margin_engine() != nullptr && app_.margin_engine()->is_insolvent(bot.account_id)) {
        return {};
    }
    const auto observations = build_observations(bot, ctx.gameweek);
    const AccountView view = build_account_view(bot);
    Decision decision = bot.spec.policy->decide(ctx, observations, view, bot.policy_rng);

    // Symbols this turn touched (a submitted order or a cancel), so the market
    // maker reacts to exactly the books that changed.
    std::set<custody::Symbol> touched;
    if (!decision.cancels.empty()) {
        for (exchange::OrderId id : decision.cancels) {
            auto it = bot.open_orders.find(id);
            if (it != bot.open_orders.end()) touched.insert(it->second.symbol);
        }
        execute_cancels(bot, decision.cancels);
    }

    for (const OrderIntent& raw : decision.orders) {
        const OrderIntent intent = clamp_intent(bot, raw);
        if (intent.qty <= 0) continue;
        if (config_.verbose) {
            const auto obs = std::find_if(observations.begin(), observations.end(),
                                          [&](const MarketObservation& o) { return o.symbol == intent.symbol; });
            std::ostringstream line;
            line << "[t" << ctx.tick << "|gw" << ctx.gameweek << "] " << bot.spec.name << " " << intent.symbol
                 << ": fair=" << (obs != observations.end() ? obs->fair_value : 0)
                 << " last=" << last_trade_.at(intent.symbol);
            if (obs != observations.end()) line << " ret=" << obs->recent_return;
            line << " -> " << side_name(intent.side) << " " << intent.qty << " @ " << intent.limit_price;
            log_line(line.str());
        }
        touched.insert(intent.symbol);
        execute_order(bot_index, intent);
    }
    return std::vector<custody::Symbol>(touched.begin(), touched.end());
}

OrderIntent SeasonSimulator::clamp_intent(const Bot& bot, const OrderIntent& intent) const {
    OrderIntent out = intent;
    if (out.limit_price < 1 || out.limit_price > exchange::MAX_PRICE || out.qty <= 0 ||
        books_.count(out.symbol) == 0) {
        out.qty = 0;
        return out;
    }
    out.qty = std::min(out.qty, exchange::MAX_QTY);

    // The shell's discipline: sells never exceed what custody can reserve
    // (mirroring the gateway's check exactly), buys never exceed settled cash
    // minus what open buys have already committed -- the gateway does NOT
    // margin-check buys, so a well-behaved client must.
    const AccountView view = build_account_view(bot);
    if (out.side == exchange::Side::Sell) {
        // sellable_or_shortable reduces to sellable() when
        // max_additional_short is empty (margin not configured) -- this is
        // NOT loosening the shell's safety clamp, it's what stops that clamp
        // from silently discarding the shorting headroom the policy itself
        // already accounted for (build_account_view populates the same field
        // the archetype read).
        out.qty = std::min(out.qty, view.sellable_or_shortable(out.symbol));
    } else {
        const custody::Cents spendable = view.spendable();
        if (spendable < out.limit_price) {
            out.qty = 0;
        } else {
            out.qty = std::min(out.qty, spendable / out.limit_price);
        }
    }
    return out;
}

void SeasonSimulator::execute_cancels(Bot& bot, const std::vector<exchange::OrderId>& cancels) {
    for (exchange::OrderId id : cancels) {
        auto open_it = bot.open_orders.find(id);
        if (open_it == bot.open_orders.end()) {
            throw std::runtime_error("sim: policy cancelled an order it does not own: " + std::to_string(id));
        }
        const custody::Symbol symbol = open_it->second.symbol;
        if (!books_.at(symbol).cancel(id)) {
            throw std::runtime_error("sim: shadow book has no resting order " + std::to_string(id));
        }
        bot.open_orders.erase(open_it);
        order_records_.erase(id);
        bot.client->send({{"type", "cancel"}, {"symbol", symbol}, {"order_id", id}});
    }
    // The fence: cancels get no response, so a portfolio round trip proves the
    // gateway strand has processed every cancel frame -- which means every
    // route_cancel is already queued on its symbol's actor, strictly before
    // any later order from any bot can reach that queue. Lock-step preserved.
    sync_portfolio(bot);
}

void SeasonSimulator::execute_order(std::size_t bot_index, const OrderIntent& intent) {
    Bot& bot = bots_[bot_index];
    ShadowBook& book = books_.at(intent.symbol);
    const std::vector<ShadowBook::Fill> expected =
        book.preview(intent.side, exchange::OrderType::Limit, intent.limit_price, intent.qty);

    bot.client->send({{"type", "new_order"},
                      {"symbol", intent.symbol},
                      {"side", side_name(intent.side)},
                      {"order_type", "limit"},
                      {"price", intent.limit_price},
                      {"qty", intent.qty}});

    // The shell pre-validated everything the gateway/engine could reject
    // EXCEPT the aggregate short-interest cap: that's a genuinely
    // SHARED resource across every account, and the shell's own headroom
    // estimate (custody::max_additional_short) is documented as non-
    // authoritative for exactly this reason -- another account's concurrent
    // short (even just resting, not yet filled) can make a fresh estimate
    // stale between computing it and this submission landing. Losing that
    // race is a legitimate outcome, not a shell defect; everything else still
    // fails the season loudly.
    const nlohmann::json response = bot.client->recv();
    if (response.value("type", "") == "reject") {
        const std::string reason = response.value("reason", "");
        if (reason == "short_interest_cap_exceeded" || reason == "insufficient_margin") return;
        throw std::runtime_error("sim: " + bot.spec.name + " submitting on " + intent.symbol +
                                 " was unexpectedly rejected: " + response.dump());
    }
    if (response.value("type", "") != "ack") {
        throw std::runtime_error("sim: " + bot.spec.name + " submitting on " + intent.symbol +
                                 " expected ack, got: " + response.dump());
    }
    const auto order_id = response.at("order_id").get<exchange::OrderId>();
    order_records_[order_id] = OrderRecord{bot_index, intent.symbol, intent.side};

    for (const ShadowBook::Fill& fill : expected) {
        const bool self_trade = fill.maker_owner == static_cast<int>(bot_index);
        if (self_trade) {
            // Both sides of this match belong to the submitting bot. The actor
            // publishes the maker side first, so it arrives first here.
            nlohmann::json maker_fill = bot.client->expect("fill", "self-trade maker side");
            if (maker_fill.at("order_id").get<exchange::OrderId>() != fill.maker_id ||
                maker_fill.at("counterparty_id").get<exchange::OrderId>() != order_id ||
                maker_fill.at("price").get<exchange::Price>() != fill.price ||
                maker_fill.at("qty").get<exchange::Qty>() != fill.qty) {
                throw std::runtime_error("sim: self-trade maker fill diverged from shadow book: " +
                                         maker_fill.dump());
            }
            apply_portfolio_frame(bot, bot.client->expect("portfolio", "self-trade maker portfolio"));
            reduce_open_order(bot, fill.maker_id, fill.qty);
        }

        nlohmann::json taker_fill = bot.client->expect("fill", bot.spec.name + " fill on " + intent.symbol);
        if (taker_fill.at("order_id").get<exchange::OrderId>() != order_id ||
            taker_fill.at("price").get<exchange::Price>() != fill.price ||
            taker_fill.at("qty").get<exchange::Qty>() != fill.qty) {
            throw std::runtime_error("sim: fill diverged from shadow book prediction: " + taker_fill.dump() +
                                     " (expected price " + std::to_string(fill.price) + " qty " +
                                     std::to_string(fill.qty) + ")");
        }
        const auto counterparty = taker_fill.at("counterparty_id").get<exchange::OrderId>();
        if (fill.maker_id == 0) {
            // First trade against this symbol's house inventory: learn its
            // wire id. It must not collide with any order the harness routed.
            if (order_records_.count(counterparty) != 0 ||
                human_order_index_.count(counterparty) != 0) {
                throw std::runtime_error("sim: house-inventory fill counterparty is a tracked order");
            }
            const exchange::Side maker_side =
                intent.side == exchange::Side::Buy ? exchange::Side::Sell : exchange::Side::Buy;
            if (!book.learn_maker_id(maker_side, fill.price, counterparty)) {
                throw std::runtime_error("sim: no unidentified maker to learn at that level");
            }
        } else if (counterparty != fill.maker_id) {
            throw std::runtime_error("sim: fill counterparty diverged from shadow book");
        }
        apply_portfolio_frame(bot, bot.client->expect("portfolio", "post-fill portfolio"));
        record_trade(intent.symbol, fill.price, fill.qty, bot.account_id, fill.maker_owner, intent.side);

        if (!self_trade) {
            if (fill.maker_owner == kMarketMakerOwner) {
                // A bot lifted/hit the market maker's resting quote: drain the
                // MM's own maker-side frame.
                read_mm_maker_fill(fill.maker_id, order_id, fill.price, fill.qty, fill.maker_exhausted);
            } else if (fill.maker_owner == kLiquidatorOwner) {
                throw std::runtime_error(
                    "sim: a bot crossed a resting liquidation order -- invariant violated");
            } else if (is_human_owner(fill.maker_owner)) {
                // A bot crossed a human's resting order: drain the human's own
                // maker-side frame, same shape as the MM's.
                read_human_maker_fill(human_index_of(fill.maker_owner), fill.maker_id, order_id,
                                      fill.price, fill.qty);
            } else if (fill.maker_owner != kHouseOwner) {
                read_maker_fill(static_cast<std::size_t>(fill.maker_owner), fill.maker_id, order_id,
                                fill.price, fill.qty);
            }
        }
    }

    const exchange::Qty rested = book.apply(order_id, static_cast<int>(bot_index), intent.side,
                                            exchange::OrderType::Limit, intent.limit_price, intent.qty);
    if (rested > 0) {
        bot.open_orders[order_id] =
            OpenOrder{order_id, intent.symbol, intent.side, intent.limit_price, rested, tick_counter_};
    } else {
        order_records_.erase(order_id);  // fully filled; nothing rests
    }
}

void SeasonSimulator::read_maker_fill(std::size_t maker_index, exchange::OrderId maker_order_id,
                                      exchange::OrderId taker_order_id, exchange::Price price,
                                      exchange::Qty qty) {
    // The actor published the maker's copy BEFORE the taker's (which the
    // harness has already read), so this frame is at or ahead of the maker's
    // socket right now: an exact blocking read, no polling.
    Bot& maker = bots_[maker_index];
    nlohmann::json fill = maker.client->expect("fill", maker.spec.name + " maker-side fill");
    if (fill.at("order_id").get<exchange::OrderId>() != maker_order_id ||
        fill.at("counterparty_id").get<exchange::OrderId>() != taker_order_id ||
        fill.at("price").get<exchange::Price>() != price || fill.at("qty").get<exchange::Qty>() != qty) {
        throw std::runtime_error("sim: maker fill diverged from shadow book: " + fill.dump());
    }
    apply_portfolio_frame(maker, maker.client->expect("portfolio", "maker post-fill portfolio"));
    reduce_open_order(maker, maker_order_id, qty);
}

void SeasonSimulator::record_trade(const custody::Symbol& symbol, exchange::Price price,
                                   exchange::Qty qty, custody::AccountId taker_account, int maker_owner,
                                   exchange::Side taker_side) {
    last_trade_[symbol] = price;
    if (current_stats_ != nullptr) {
        current_stats_->trades += 1;
        current_stats_->volume += qty;
        current_stats_->notional += custody::notional_cents(price, qty);
    }
    // Every public print feeds the market maker's fair-value model and marks,
    // exactly like a real MM watching the public tape -- including its own
    // fills (this is the sole place every trade is observed once).
    if (mm_) mm_->engine->on_trade(symbol, price);
    // The same single observation point re-marks every account
    // short in this symbol -- MarginEngine's own event-driven contract (never
    // polling), fed the harness's real simulated-clock reading, not wall time.
    if (app_.margin_engine() != nullptr) app_.margin_engine()->on_price_update(symbol, price, clock_.now());

    // Both sides of this fill are already verified: the taker frame was read
    // and matched against the shadow book above, and the maker is the shadow
    // book's predicted owner (its own frame is read before the next action).
    const custody::AccountId maker = account_of_owner(maker_owner);
    const custody::AccountId buyer = taker_side == exchange::Side::Buy ? taker_account : maker;
    const custody::AccountId seller = taker_side == exchange::Side::Buy ? maker : taker_account;
    // The per-side transaction fee + (house sells only) the IPO
    // diversion, computed with the SAME bps math the real ledger charged --
    // unconditionally, NOT just when recording, since the server-side ledger
    // deducts this fee on every fill regardless of whether the harness is
    // recording. Both 0 when the economy is off, so nothing below fires.
    const custody::Cents proceeds = custody::notional_cents(price, qty);
    const custody::Cents fee = custody::bps_amount(proceeds, config_.economy.transaction_fee_bps);
    const custody::Cents diversion =
        seller == custody::HOUSE_ACCOUNT
            ? custody::bps_amount(proceeds, config_.economy.ipo_proceeds_pool_bps)
            : 0;

    // The MM pays the fee on whichever side it's on, exactly like any other
    // account -- deliberately not exempted, even though it generates the most
    // volume. Its own P&L engine must be told, or its independent
    // expected_cash() invariant check diverges from the real ledger and the
    // season aborts.
    if (mm_ && fee != 0) {
        if (buyer == mm_->account_id || seller == mm_->account_id) mm_->engine->on_fee(fee);
    }

    if (config_.recording != nullptr) {
        // The observer view deliberately names both accounts -- that elevated
        // access is this feed's whole point.
        config_.recording->append(observer::trade_event(clock_.now(), current_gameweek_, symbol,
                                                        price, qty, buyer, seller, taker_side, fee,
                                                        diversion));
    }
}

void SeasonSimulator::reduce_open_order(Bot& bot, exchange::OrderId id, exchange::Qty qty) {
    auto it = bot.open_orders.find(id);
    if (it == bot.open_orders.end()) {
        throw std::runtime_error("sim: fill against an order the harness does not track");
    }
    it->second.remaining -= qty;
    if (it->second.remaining <= 0) {
        bot.open_orders.erase(it);
        order_records_.erase(id);
    }
}

void SeasonSimulator::sync_portfolio(Bot& bot) {
    bot.client->send({{"type", "get_portfolio"}});
    apply_portfolio_frame(bot, bot.client->expect("portfolio", "syncing " + bot.spec.name));
}

void SeasonSimulator::apply_portfolio_frame(Bot& bot, const nlohmann::json& frame) {
    bot.cash = frame.at("cash").get<custody::Cents>();
    bot.positions.clear();
    for (const auto& row : frame.at("positions")) {
        const auto qty = row.at("qty").get<custody::Shares>();
        if (qty != 0) bot.positions[row.at("symbol").get<custody::Symbol>()] = qty;
    }
}

// --- the market maker as a lock-step participant ---------------------
//
// The MM speaks the same gateway protocol as a bot and is subject to the same
// shadow-book discipline: every order previewed before it is sent, every fill
// read by exact count, every cancel fenced by a portfolio round trip. The only
// structural difference is cadence -- it re-quotes on a heartbeat and reacts to
// touched books rather than taking one scripted turn per round.

void SeasonSimulator::connect_and_sign_up_mm(unsigned short port) {
    if (!config_.market_maker) return;
    const std::uint32_t last_gw =
        config_.max_gameweeks == 0 ? world_->total_gameweeks()
                                   : std::min(config_.max_gameweeks, world_->total_gameweeks());
    mm_ = std::make_unique<MarketMakerParticipant>();
    mm_->client = std::make_unique<GatewayBotClient>(client_io_, port);
    mm_->engine = std::make_unique<MarketMakerEngine>(*config_.market_maker, world_->fixtures(), last_gw,
                                                      config_.verbose);
    mm_->client->send({{"type", "signup"}, {"broker_name", "MarketMaker"}});
    const nlohmann::json welcome = mm_->client->expect("welcome", "signing up the market maker");
    mm_->account_id = welcome.at("account_id").get<custody::AccountId>();
    mm_->cash = welcome.at("starting_cash").get<custody::Cents>();
    if (config_.recording != nullptr) {
        config_.recording->append(observer::account_created_event(
            clock_.now(), mm_->account_id, "MarketMaker", mm_->cash, /*is_house=*/false));
    }
}

// --- forced liquidation as a lock-step participant ------------------
//
// The single deliberate privilege exception: authenticated as the
// reserved LIQUIDATOR_ACCOUNT (never via signup -- it isn't a broker), it
// still submits through the SAME gateway as any client, gated by the SAME
// on_behalf_of validation every other session gets rejected for. Its decision
// core (custody::LiquidationExecutor) is pure; this is only the transport.

void SeasonSimulator::connect_and_authenticate_liquidator(unsigned short port) {
    if (!config_.margin) return;
    liquidation_ = std::make_unique<LiquidationParticipant>();
    liquidation_->client = std::make_unique<GatewayBotClient>(client_io_, port);
    liquidation_->client->send({{"type", "authenticate"},
                               {"account_id", custody::LIQUIDATOR_ACCOUNT},
                               {"token", app_.liquidator_token()}});
    liquidation_->client->expect("welcome", "authenticating the liquidation executor");
    liquidation_->executor = std::make_unique<custody::LiquidationExecutor>(
        app_.ledger(), *app_.margin_engine(), liquidation_asks_, *config_.margin);

    // The breach handler runs synchronously on THIS (orchestrator) thread, at
    // the exact real-ledger observation point MarginEngine already computed
    // (no shadow prediction to verify it against, unlike a fill) -- so it is
    // both where the account gets queued for liquidation AND where the
    // MarginCall event is recorded (the harness's own thread, a verified
    // point).
    app_.margin_engine()->set_breach_handler(
        [this](custody::AccountId account, const custody::Symbol&, custody::MarginState state) {
            pending_liquidations_.insert(account);
            if (config_.recording != nullptr) {
                config_.recording->append(observer::margin_call_event(
                    clock_.now(), current_gameweek_, account, state.equity, state.short_liability));
            }
        });
}

void SeasonSimulator::process_liquidations() {
    if (!liquidation_) return;
    for (auto it = pending_liquidations_.begin(); it != pending_liquidations_.end();) {
        const custody::AccountId account = *it;
        int guard = 0;
        while (auto plan = liquidation_->executor->next_order(account)) {
            liquidation_execute_order(account, *plan);
            if (++guard > 1'000) {
                throw std::runtime_error("sim: liquidation loop exceeded its iteration bound for account " +
                                         std::to_string(account));
            }
        }
        liquidation_->executor->on_fill_settled(account);
        if (config_.recording != nullptr && app_.margin_engine()->is_insolvent(account) &&
            recorded_insolvent_.insert(account).second) {
            config_.recording->append(observer::insolvency_event(
                clock_.now(), current_gameweek_, account, app_.margin_engine()->state(account).equity));
        }
        // Still breached (the loop above stopped only because the book was
        // too thin to act on right now, per the "fails visibly" rule -- not
        // because it fired MarginEngine's latch again) -- leave it pending
        // for the next round's retry rather than looping forever this round.
        if (!app_.margin_engine()->state(account).breached) {
            it = pending_liquidations_.erase(it);
        } else {
            ++it;
        }
    }
}

void SeasonSimulator::liquidation_execute_order(custody::AccountId account,
                                                const custody::LiquidationOrder& plan) {
    ShadowBook& book = books_.at(plan.symbol);
    const std::vector<ShadowBook::Fill> expected =
        book.preview(exchange::Side::Buy, exchange::OrderType::Limit, plan.limit_price, plan.qty);

    liquidation_->client->send({{"type", "new_order"},
                               {"symbol", plan.symbol},
                               {"side", "buy"},
                               {"order_type", "limit"},
                               {"price", plan.limit_price},
                               {"qty", plan.qty},
                               {"on_behalf_of", account}});
    const nlohmann::json ack =
        liquidation_->client->expect("ack", "liquidating account " + std::to_string(account));
    const auto order_id = ack.at("order_id").get<exchange::OrderId>();

    // A bounded marketable buy: it either fully crosses `expected` or leaves a
    // remainder that would rest -- which this immediately cancels below,
    // rather than letting a liquidation order linger in the book (avoiding
    // the need for any other participant to ever special-case kLiquidatorOwner
    // as a maker). So the liquidator is always the taker here, never a maker
    // observed by anyone else.
    for (const ShadowBook::Fill& fill : expected) {
        const nlohmann::json taker_fill =
            liquidation_->client->expect("fill", "liquidation fill on " + plan.symbol);
        if (taker_fill.at("order_id").get<exchange::OrderId>() != order_id ||
            taker_fill.at("price").get<exchange::Price>() != fill.price ||
            taker_fill.at("qty").get<exchange::Qty>() != fill.qty) {
            throw std::runtime_error("sim: liquidation fill diverged from shadow book: " + taker_fill.dump());
        }
        const auto counterparty = taker_fill.at("counterparty_id").get<exchange::OrderId>();
        if (fill.maker_id == 0) {
            if (order_records_.count(counterparty) != 0 || (mm_ && mm_->orders.count(counterparty) != 0) ||
                human_order_index_.count(counterparty) != 0) {
                throw std::runtime_error("sim: liquidation house-inventory fill counterparty is a tracked order");
            }
            if (!book.learn_maker_id(exchange::Side::Sell, fill.price, counterparty)) {
                throw std::runtime_error("sim: no unidentified maker to learn at that level (liquidation)");
            }
        } else if (counterparty != fill.maker_id) {
            throw std::runtime_error("sim: liquidation fill counterparty diverged from shadow book");
        }
        // Attributed to `account` (on_behalf_of), never the liquidator itself.
        record_trade(plan.symbol, fill.price, fill.qty, account, fill.maker_owner, exchange::Side::Buy);
        if (config_.recording != nullptr) {
            config_.recording->append(observer::forced_liquidation_event(
                clock_.now(), current_gameweek_, account, plan.symbol, fill.price, fill.qty));
        }

        if (fill.maker_owner == kMarketMakerOwner) {
            read_mm_maker_fill(fill.maker_id, order_id, fill.price, fill.qty, fill.maker_exhausted);
        } else if (is_human_owner(fill.maker_owner)) {
            read_human_maker_fill(human_index_of(fill.maker_owner), fill.maker_id, order_id, fill.price,
                                  fill.qty);
        } else if (fill.maker_owner != kHouseOwner) {
            read_maker_fill(static_cast<std::size_t>(fill.maker_owner), fill.maker_id, order_id, fill.price,
                            fill.qty);
        }
    }

    const exchange::Qty rested = book.apply(order_id, kLiquidatorOwner, exchange::Side::Buy,
                                            exchange::OrderType::Limit, plan.limit_price, plan.qty);
    if (rested > 0) {
        if (!book.cancel(order_id)) {
            throw std::runtime_error("sim: could not cancel a liquidation order's resting remainder");
        }
        liquidation_->client->send({{"type", "cancel"}, {"symbol", plan.symbol}, {"order_id", order_id}});
    }
    // The fence: proves the gateway strand processed the (possible) cancel
    // frame, and refreshes the target's own tracked view for its next turn.
    sync_target_portfolio(account);
}

void SeasonSimulator::sync_target_portfolio(custody::AccountId account) {
    if (mm_ && mm_->account_id == account) {
        mm_sync_portfolio();
        return;
    }
    for (Bot& bot : bots_) {
        if (bot.account_id == account) {
            sync_portfolio(bot);
            return;
        }
    }
    for (HumanParticipant& human : humans_) {
        if (human.account_id == account) {
            human_sync_portfolio(human);
            return;
        }
    }
    throw std::runtime_error("sim: liquidation target account not found among bots/MM/humans: " +
                             std::to_string(account));
}

void SeasonSimulator::seed_market_maker() {
    if (!mm_) return;
    // The opening two-sided-liquidity provider buys its inventory from the same
    // IPO ask a broker would.
    std::vector<custody::Symbol> all;
    all.reserve(config_.clubs.size());
    for (const auto& club : config_.clubs) all.push_back(club.symbol);
    const MarketMakerDecision seed = mm_->engine->initial_inventory(mm_observations(all), mm_->cash);
    mm_execute_decision(seed);
}

std::vector<QuoteObservation> SeasonSimulator::mm_observations(
    const std::vector<custody::Symbol>& symbols) const {
    std::vector<QuoteObservation> observations;
    observations.reserve(symbols.size());
    for (const custody::Symbol& symbol : symbols) {
        const ShadowBook& book = books_.at(symbol);
        QuoteObservation obs;
        obs.symbol = symbol;
        obs.last_trade = last_trade_.at(symbol);
        // Exactly what the public market-data feed carries: last print + aggregated
        // touch (which folds in the MM's OWN resting quotes -- the engine
        // de-dupes those via its tracked orders, never peeking past the feed).
        obs.best_bid = book.best_bid();
        obs.best_ask = book.best_ask();
        obs.best_bid_qty = book.best_bid_qty();
        obs.best_ask_qty = book.best_ask_qty();
        observations.push_back(std::move(obs));
    }
    return observations;
}

void SeasonSimulator::mm_turn(const std::vector<custody::Symbol>& symbols) {
    if (!mm_ || symbols.empty()) return;
    // An insolvent MM stays halted (trading disabled is the defined
    // terminal state) -- same discipline as a bot's take_turn skip below.
    if (app_.margin_engine() != nullptr && app_.margin_engine()->is_insolvent(mm_->account_id)) return;
    const std::vector<QuoteObservation> observations = mm_observations(symbols);
    const MarketMakerDecision decision = mm_->engine->decide(
        clock_.now(), observations, mm_->positions, mm_->cash, config_.margin ? &*config_.margin : nullptr);
    mm_execute_decision(decision);
}

void SeasonSimulator::mm_execute_decision(const MarketMakerDecision& decision) {
    for (const std::string& line : decision.log) log_line(line);
    if (!decision.cancels.empty()) mm_execute_cancels(decision.cancels);
    for (const OrderIntent& intent : decision.orders) mm_execute_order(intent);
}

void SeasonSimulator::mm_execute_cancels(const std::vector<exchange::OrderId>& cancels) {
    for (exchange::OrderId id : cancels) {
        auto it = mm_->orders.find(id);
        if (it == mm_->orders.end()) {
            throw std::runtime_error("sim: market maker cancelled an order it does not track: " +
                                     std::to_string(id));
        }
        const custody::Symbol symbol = it->second.first;
        if (!books_.at(symbol).cancel(id)) {
            throw std::runtime_error("sim: shadow book has no resting MM order " + std::to_string(id));
        }
        mm_->orders.erase(it);
        mm_->client->send({{"type", "cancel"}, {"symbol", symbol}, {"order_id", id}});
    }
    // The same fence bots use: a portfolio round trip proves every cancel frame
    // has been processed by the gateway strand before any later order can reach
    // an actor queue (same lock-step discipline preserved for the MM too).
    mm_sync_portfolio();
}

void SeasonSimulator::mm_execute_order(const OrderIntent& intent) {
    ShadowBook& book = books_.at(intent.symbol);
    const std::vector<ShadowBook::Fill> expected =
        book.preview(intent.side, exchange::OrderType::Limit, intent.limit_price, intent.qty);

    mm_->client->send({{"type", "new_order"},
                       {"symbol", intent.symbol},
                       {"side", side_name(intent.side)},
                       {"order_type", "limit"},
                       {"price", intent.limit_price},
                       {"qty", intent.qty}});
    // Same grace as bots' execute_order: the aggregate short-interest
    // cap is a shared resource, so an occasional legitimate reject racing a
    // bot's concurrent short is not a shell defect.
    const nlohmann::json response = mm_->client->recv();
    if (response.value("type", "") == "reject") {
        const std::string reason = response.value("reason", "");
        if (reason == "short_interest_cap_exceeded" || reason == "insufficient_margin") return;
        throw std::runtime_error("sim: market maker submitting on " + intent.symbol +
                                 " was unexpectedly rejected: " + response.dump());
    }
    if (response.value("type", "") != "ack") {
        throw std::runtime_error("sim: market maker submitting on " + intent.symbol +
                                 " expected ack, got: " + response.dump());
    }
    const auto order_id = response.at("order_id").get<exchange::OrderId>();
    const std::int64_t now = clock_.now();

    // Any fills here belong to the MM's OWN aggressing order (a seed buy or an
    // inventory unwind) -- a normal quote rests and produces none. So the MM is
    // the taker on every fill in this loop.
    for (const ShadowBook::Fill& fill : expected) {
        if (fill.maker_owner == kMarketMakerOwner) {
            // The MM never crosses its own quote: it cancels a symbol's resting
            // orders before an unwind, and its two normal quotes never cross.
            throw std::runtime_error("sim: market maker self-trade -- should be impossible");
        }
        const nlohmann::json taker_fill =
            mm_->client->expect("fill", "market maker fill on " + intent.symbol);
        if (taker_fill.at("order_id").get<exchange::OrderId>() != order_id ||
            taker_fill.at("price").get<exchange::Price>() != fill.price ||
            taker_fill.at("qty").get<exchange::Qty>() != fill.qty) {
            throw std::runtime_error("sim: MM fill diverged from shadow book prediction: " +
                                     taker_fill.dump());
        }
        const auto counterparty = taker_fill.at("counterparty_id").get<exchange::OrderId>();
        if (fill.maker_id == 0) {
            if (order_records_.count(counterparty) != 0 || mm_->orders.count(counterparty) != 0 ||
                human_order_index_.count(counterparty) != 0) {
                throw std::runtime_error("sim: MM house-inventory fill counterparty is a tracked order");
            }
            const exchange::Side maker_side =
                intent.side == exchange::Side::Buy ? exchange::Side::Sell : exchange::Side::Buy;
            if (!book.learn_maker_id(maker_side, fill.price, counterparty)) {
                throw std::runtime_error("sim: no unidentified maker to learn at that level (MM)");
            }
        } else if (counterparty != fill.maker_id) {
            throw std::runtime_error("sim: MM fill counterparty diverged from shadow book");
        }
        apply_mm_portfolio_frame(mm_->client->expect("portfolio", "MM post-fill portfolio"));
        record_trade(intent.symbol, fill.price, fill.qty, mm_->account_id, fill.maker_owner, intent.side);
        mm_->engine->on_own_fill(intent.symbol, intent.side, fill.price, fill.qty, order_id, /*taker=*/true,
                                 now);

        if (fill.maker_owner == kLiquidatorOwner) {
            throw std::runtime_error(
                "sim: the market maker crossed a resting liquidation order -- invariant violated");
        }
        if (is_human_owner(fill.maker_owner)) {
            read_human_maker_fill(human_index_of(fill.maker_owner), fill.maker_id, order_id, fill.price,
                                  fill.qty);
        } else if (fill.maker_owner != kHouseOwner) {
            read_maker_fill(static_cast<std::size_t>(fill.maker_owner), fill.maker_id, order_id, fill.price,
                            fill.qty);
        }
    }

    const exchange::Qty rested = book.apply(order_id, kMarketMakerOwner, intent.side,
                                            exchange::OrderType::Limit, intent.limit_price, intent.qty);
    mm_->engine->on_order_placed(intent.symbol, intent.side, order_id, intent.limit_price, intent.qty,
                                 rested);
    if (rested > 0) {
        mm_->orders[order_id] = {intent.symbol, intent.side};
    }
}

void SeasonSimulator::read_mm_maker_fill(exchange::OrderId maker_id, exchange::OrderId taker_id,
                                         exchange::Price price, exchange::Qty qty, bool maker_exhausted) {
    auto it = mm_->orders.find(maker_id);
    if (it == mm_->orders.end()) {
        throw std::runtime_error("sim: MM maker fill for an order the harness does not track: " +
                                 std::to_string(maker_id));
    }
    const custody::Symbol symbol = it->second.first;
    const exchange::Side side = it->second.second;
    const nlohmann::json fill = mm_->client->expect("fill", "market maker maker-side fill");
    if (fill.at("order_id").get<exchange::OrderId>() != maker_id ||
        fill.at("counterparty_id").get<exchange::OrderId>() != taker_id ||
        fill.at("price").get<exchange::Price>() != price || fill.at("qty").get<exchange::Qty>() != qty) {
        throw std::runtime_error("sim: MM maker fill diverged from shadow book: " + fill.dump());
    }
    apply_mm_portfolio_frame(mm_->client->expect("portfolio", "MM maker post-fill portfolio"));
    mm_->engine->on_own_fill(symbol, side, price, qty, maker_id, /*taker=*/false, clock_.now());
    if (maker_exhausted) mm_->orders.erase(it);
}

void SeasonSimulator::mm_sync_portfolio() {
    mm_->client->send({{"type", "get_portfolio"}});
    apply_mm_portfolio_frame(mm_->client->expect("portfolio", "syncing the market maker"));
}

void SeasonSimulator::apply_mm_portfolio_frame(const nlohmann::json& frame) {
    mm_->cash = frame.at("cash").get<custody::Cents>();
    mm_->positions.clear();
    for (const auto& row : frame.at("positions")) {
        const auto qty = row.at("qty").get<custody::Shares>();
        if (qty != 0) mm_->positions[row.at("symbol").get<custody::Symbol>()] = qty;
    }
}

// --- human players as lock-step participants (Phase 13) ---------------------
//
// A human is the third special participant shape: a real authenticated gateway
// session driven by the orchestrator thread, one complete lock-step action per
// command from the GameweekController. Every order is previewed against the
// shadow book and every fill read by exact count, so the bots'/MM's own frame
// accounting is untouched by a human trading in their midst. The one
// behavioral difference from a bot shell: a human's invalid or unaffordable
// order is an EXPECTED outcome returned to the UI, never a season-fatal shell
// defect.

std::size_t SeasonSimulator::human_join(const std::string& name, custody::Cents starting_cash) {
    // Trusted in-process signup with the explicit onboarding amount (the wire
    // protocol cannot express an amount, so no client can mint cash); the WS
    // session then authenticates with the returned token -- the same
    // credential path as any reconnecting broker, and every subsequent order
    // flows through the ordinary gateway validation/reservation/attribution.
    const custody::SignupResult result = app_.registry().signup(name, starting_cash);
    HumanParticipant human;
    human.name = name;
    human.client = std::make_unique<GatewayBotClient>(client_io_, app_.server().order_entry_ws_port());
    human.client->send({{"type", "authenticate"},
                        {"account_id", result.account.id},
                        {"token", result.token}});
    human.client->expect("welcome", "authenticating human " + name);
    human.account_id = result.account.id;
    human.cash = starting_cash;
    if (config_.recording != nullptr) {
        config_.recording->append(observer::account_created_event(
            clock_.now(), human.account_id, name, starting_cash, /*is_house=*/false));
    }
    humans_.push_back(std::move(human));
    return humans_.size() - 1;
}

AccountView SeasonSimulator::build_human_view(const HumanParticipant& human) const {
    AccountView view;
    view.cash = human.cash;
    view.positions = human.positions;
    for (const auto& [id, order] : human.open_orders) {  // std::map: ascending id
        view.open_orders.push_back(order);
        if (order.side == exchange::Side::Buy) {
            view.buy_exposure += custody::notional_cents(order.price, order.remaining);
        } else {
            view.open_sell_qty[order.symbol] += order.remaining;
        }
    }
    if (config_.margin) {
        for (const auto& club : config_.clubs) {
            view.max_additional_short[club.symbol] = custody::max_additional_short(
                app_.ledger(), app_.price_cache(), human.account_id, club.symbol, *config_.margin);
        }
    }
    return view;
}

HumanOrderResult SeasonSimulator::human_submit(std::size_t human_index, const OrderIntent& intent) {
    HumanParticipant& human = humans_.at(human_index);
    HumanOrderResult out;
    if (app_.margin_engine() != nullptr && app_.margin_engine()->is_insolvent(human.account_id)) {
        out.reject_reason = "account_insolvent";
        return out;
    }
    if (intent.qty <= 0 || intent.qty > exchange::MAX_QTY || intent.limit_price < 1 ||
        intent.limit_price > exchange::MAX_PRICE || books_.count(intent.symbol) == 0) {
        out.reject_reason = "invalid_order";
        return out;
    }
    // The same shell discipline clamp_intent gives bots, surfaced as a reason
    // instead of a silent clamp: buys must be covered by settled cash minus
    // open buy commitments (the gateway deliberately does not margin-check
    // buys), sells by held shares or margin headroom.
    const AccountView view = build_human_view(human);
    if (intent.side == exchange::Side::Buy) {
        if (custody::notional_cents(intent.limit_price, intent.qty) > view.spendable()) {
            out.reject_reason = "insufficient_cash";
            return out;
        }
    } else if (intent.qty > view.sellable_or_shortable(intent.symbol)) {
        out.reject_reason = config_.margin ? "insufficient_margin" : "insufficient_shares";
        return out;
    }

    ShadowBook& book = books_.at(intent.symbol);
    const std::vector<ShadowBook::Fill> expected =
        book.preview(intent.side, exchange::OrderType::Limit, intent.limit_price, intent.qty);

    human.client->send({{"type", "new_order"},
                        {"symbol", intent.symbol},
                        {"side", side_name(intent.side)},
                        {"order_type", "limit"},
                        {"price", intent.limit_price},
                        {"qty", intent.qty}});
    const nlohmann::json response = human.client->recv();
    if (response.value("type", "") == "reject") {
        // The engine never accepted it, so no fills follow and the shadow book
        // is untouched -- report the gateway's reason back to the UI.
        out.reject_reason = response.value("reason", "rejected");
        return out;
    }
    if (response.value("type", "") != "ack") {
        throw std::runtime_error("sim: human order expected ack, got: " + response.dump());
    }
    const auto order_id = response.at("order_id").get<exchange::OrderId>();
    const int owner = human_owner_tag(human_index);

    custody::Cents notional_sum = 0;
    for (const ShadowBook::Fill& fill : expected) {
        const bool self_trade = fill.maker_owner == owner;
        if (self_trade) {
            // Both sides belong to this human (they crossed their own resting
            // order). The actor publishes the maker side first.
            nlohmann::json maker_fill = human.client->expect("fill", "human self-trade maker side");
            if (maker_fill.at("order_id").get<exchange::OrderId>() != fill.maker_id ||
                maker_fill.at("counterparty_id").get<exchange::OrderId>() != order_id ||
                maker_fill.at("price").get<exchange::Price>() != fill.price ||
                maker_fill.at("qty").get<exchange::Qty>() != fill.qty) {
                throw std::runtime_error("sim: human self-trade maker fill diverged from shadow book: " +
                                         maker_fill.dump());
            }
            apply_human_portfolio_frame(human,
                                        human.client->expect("portfolio", "human self-trade maker portfolio"));
            reduce_human_open_order(human_index, fill.maker_id, fill.qty);
        }

        nlohmann::json taker_fill = human.client->expect("fill", human.name + " fill on " + intent.symbol);
        if (taker_fill.at("order_id").get<exchange::OrderId>() != order_id ||
            taker_fill.at("price").get<exchange::Price>() != fill.price ||
            taker_fill.at("qty").get<exchange::Qty>() != fill.qty) {
            throw std::runtime_error("sim: human fill diverged from shadow book prediction: " +
                                     taker_fill.dump());
        }
        const auto counterparty = taker_fill.at("counterparty_id").get<exchange::OrderId>();
        if (fill.maker_id == 0) {
            if (order_records_.count(counterparty) != 0 || (mm_ && mm_->orders.count(counterparty) != 0) ||
                human_order_index_.count(counterparty) != 0) {
                throw std::runtime_error("sim: human house-inventory fill counterparty is a tracked order");
            }
            const exchange::Side maker_side =
                intent.side == exchange::Side::Buy ? exchange::Side::Sell : exchange::Side::Buy;
            if (!book.learn_maker_id(maker_side, fill.price, counterparty)) {
                throw std::runtime_error("sim: no unidentified maker to learn at that level (human)");
            }
        } else if (counterparty != fill.maker_id) {
            throw std::runtime_error("sim: human fill counterparty diverged from shadow book");
        }
        apply_human_portfolio_frame(human, human.client->expect("portfolio", "human post-fill portfolio"));
        note_human_fill(human, intent.symbol, intent.side, fill.price, fill.qty);
        record_trade(intent.symbol, fill.price, fill.qty, human.account_id, fill.maker_owner, intent.side);
        out.filled += fill.qty;
        notional_sum += custody::notional_cents(fill.price, fill.qty);

        if (!self_trade) {
            if (fill.maker_owner == kMarketMakerOwner) {
                read_mm_maker_fill(fill.maker_id, order_id, fill.price, fill.qty, fill.maker_exhausted);
            } else if (fill.maker_owner == kLiquidatorOwner) {
                throw std::runtime_error(
                    "sim: a human crossed a resting liquidation order -- invariant violated");
            } else if (is_human_owner(fill.maker_owner)) {
                read_human_maker_fill(human_index_of(fill.maker_owner), fill.maker_id, order_id, fill.price,
                                      fill.qty);
            } else if (fill.maker_owner != kHouseOwner) {
                read_maker_fill(static_cast<std::size_t>(fill.maker_owner), fill.maker_id, order_id,
                                fill.price, fill.qty);
            }
        }
    }

    const exchange::Qty rested = book.apply(order_id, owner, intent.side, exchange::OrderType::Limit,
                                            intent.limit_price, intent.qty);
    if (rested > 0) {
        human.open_orders[order_id] =
            OpenOrder{order_id, intent.symbol, intent.side, intent.limit_price, rested, tick_counter_};
        human_order_index_[order_id] = human_index;
    }
    out.accepted = true;
    out.order_id = order_id;
    out.rested = rested;
    out.notional = notional_sum;
    if (out.filled > 0) out.avg_price = notional_sum / out.filled;

    // The market maker reacts to the touched book exactly as it does after a
    // bot's turn, so the human always faces a freshly re-quoted market.
    if (mm_) mm_turn({intent.symbol});
    return out;
}

bool SeasonSimulator::human_cancel(std::size_t human_index, exchange::OrderId order_id) {
    HumanParticipant& human = humans_.at(human_index);
    auto it = human.open_orders.find(order_id);
    // Unknown or already-consumed id: a UI race (e.g. the order just filled),
    // not a protocol defect -- report failure, don't abort the season.
    if (it == human.open_orders.end()) return false;
    const custody::Symbol symbol = it->second.symbol;
    if (!books_.at(symbol).cancel(order_id)) {
        throw std::runtime_error("sim: shadow book has no resting human order " + std::to_string(order_id));
    }
    human.open_orders.erase(it);
    human_order_index_.erase(order_id);
    human.client->send({{"type", "cancel"}, {"symbol", symbol}, {"order_id", order_id}});
    // The same fence bots use after cancels.
    human_sync_portfolio(human);
    if (mm_) mm_turn({symbol});
    return true;
}

void SeasonSimulator::read_human_maker_fill(std::size_t human_index, exchange::OrderId maker_order_id,
                                            exchange::OrderId taker_order_id, exchange::Price price,
                                            exchange::Qty qty) {
    HumanParticipant& human = humans_.at(human_index);
    nlohmann::json fill = human.client->expect("fill", human.name + " maker-side fill");
    if (fill.at("order_id").get<exchange::OrderId>() != maker_order_id ||
        fill.at("counterparty_id").get<exchange::OrderId>() != taker_order_id ||
        fill.at("price").get<exchange::Price>() != price || fill.at("qty").get<exchange::Qty>() != qty) {
        throw std::runtime_error("sim: human maker fill diverged from shadow book: " + fill.dump());
    }
    apply_human_portfolio_frame(human, human.client->expect("portfolio", "human maker post-fill portfolio"));
    // The human is the maker here, so the trade fills on their resting order's
    // side. Read it before reduce_human_open_order (which may erase the order).
    const auto order_it = human.open_orders.find(maker_order_id);
    if (order_it != human.open_orders.end()) {
        note_human_fill(human, order_it->second.symbol, order_it->second.side, price, qty);
    }
    reduce_human_open_order(human_index, maker_order_id, qty);
}

void SeasonSimulator::note_human_fill(HumanParticipant& human, const custody::Symbol& symbol,
                                      exchange::Side side, exchange::Price price, exchange::Qty qty) {
    Lot& lot = human.lots[symbol];
    const custody::Shares signed_qty = side == exchange::Side::Buy ? qty : -qty;
    const custody::Cents fill_cost = custody::notional_cents(price, qty);
    const bool same_direction = lot.qty == 0 || (lot.qty > 0) == (signed_qty > 0);
    if (same_direction) {
        // Opening or adding: accumulate cost, weighted average falls out of
        // basis / |qty|.
        lot.basis += fill_cost;
        lot.qty += signed_qty;
    } else {
        const custody::Shares closing = std::min<custody::Shares>(qty, std::abs(lot.qty));
        // Reduce basis proportionally for the closed portion (realized P&L is
        // the price difference, which we don't need to track for display).
        lot.basis -= custody::Cents(lot.basis * closing / std::abs(lot.qty));
        lot.qty += signed_qty;
        if (lot.qty == 0) {
            lot.basis = 0;
        } else if ((lot.qty > 0) != (signed_qty < 0)) {
            // Flipped through zero: the remainder opens a fresh position at this
            // fill's price.
            const custody::Shares remainder = qty - closing;
            lot.basis = custody::notional_cents(price, remainder);
        }
    }
    if (lot.qty == 0) human.lots.erase(symbol);
}

void SeasonSimulator::reduce_human_open_order(std::size_t human_index, exchange::OrderId id,
                                              exchange::Qty qty) {
    HumanParticipant& human = humans_.at(human_index);
    auto it = human.open_orders.find(id);
    if (it == human.open_orders.end()) {
        throw std::runtime_error("sim: fill against a human order the harness does not track");
    }
    it->second.remaining -= qty;
    if (it->second.remaining <= 0) {
        human.open_orders.erase(it);
        human_order_index_.erase(id);
    }
}

void SeasonSimulator::human_sync_portfolio(HumanParticipant& human) {
    human.client->send({{"type", "get_portfolio"}});
    apply_human_portfolio_frame(human, human.client->expect("portfolio", "syncing " + human.name));
}

void SeasonSimulator::apply_human_portfolio_frame(HumanParticipant& human, const nlohmann::json& frame) {
    human.cash = frame.at("cash").get<custody::Cents>();
    human.positions.clear();
    for (const auto& row : frame.at("positions")) {
        const auto qty = row.at("qty").get<custody::Shares>();
        if (qty != 0) human.positions[row.at("symbol").get<custody::Symbol>()] = qty;
    }
}

custody::AccountId SeasonSimulator::human_account(std::size_t human_index) const {
    return humans_.at(human_index).account_id;
}

custody::Cents SeasonSimulator::human_cash(std::size_t human_index) const {
    return humans_.at(human_index).cash;
}

const std::map<custody::Symbol, custody::Shares>& SeasonSimulator::human_positions(
    std::size_t human_index) const {
    return humans_.at(human_index).positions;
}

const std::map<exchange::OrderId, OpenOrder>& SeasonSimulator::human_open_orders(
    std::size_t human_index) const {
    return humans_.at(human_index).open_orders;
}

std::map<custody::Symbol, custody::Cents> SeasonSimulator::human_avg_costs(std::size_t human_index) const {
    std::map<custody::Symbol, custody::Cents> out;
    for (const auto& [symbol, lot] : humans_.at(human_index).lots) {
        if (lot.qty != 0) out[symbol] = lot.basis / std::abs(lot.qty);
    }
    return out;
}

std::map<custody::Symbol, SeasonSimulator::TopOfBook> SeasonSimulator::top_of_book() const {
    std::map<custody::Symbol, TopOfBook> out;
    for (const auto& [symbol, book] : books_) {
        out[symbol] = TopOfBook{book.best_bid(), book.best_ask()};
    }
    return out;
}

// --- season phases -------------------------------------------------------------

std::int64_t SeasonSimulator::kickoff_of(std::uint32_t gameweek) const {
    return config_.world.first_kickoff_epoch_s +
           static_cast<std::int64_t>(gameweek - 1) * config_.world.gameweek_spacing_s;
}

void SeasonSimulator::underwriter_step(std::uint32_t gameweek) {
    if (config_.stabilization_window_gameweeks == 0) return;  // disabled: static IPO ask
    const std::uint32_t window = config_.stabilization_window_gameweeks;

    for (const auto& club : config_.clubs) {
        const custody::Symbol& symbol = club.symbol;
        auto it = house_ask_price_.find(symbol);
        if (it == house_ask_price_.end()) continue;  // already retired to treasury

        ShadowBook& book = books_.at(symbol);
        if (gameweek <= window) {
            // Declining offer schedule, clamped to rest strictly ABOVE the best
            // bid so the underwriter is always a maker (never crosses resting
            // bids into unpredicted taker fills the harness doesn't drive).
            const exchange::Price opening = custody::opening_price(club, config_.listing);
            const double factor =
                std::max(0.0, 1.0 - config_.stabilization_price_decline * static_cast<double>(gameweek - 1));
            const auto target =
                std::max<exchange::Price>(1, static_cast<exchange::Price>(std::llround(
                                                 static_cast<double>(opening) * factor)));
            const exchange::Price bid = book.best_bid();
            const exchange::Price new_price = std::max<exchange::Price>(target, bid + 1);
            if (new_price == it->second) continue;  // unchanged (gw1, or clamp held it)

            // Re-post the house's whole remaining inventory (the ledger position
            // is the source of truth for the quantity, so the shadow book and
            // the real engine agree exactly) at the new maker price.
            const custody::Shares house_pos = app_.ledger().position(custody::HOUSE_ACCOUNT, symbol);
            book.withdraw_owner(kHouseOwner);
            app_.reprice_house(symbol, new_price);
            if (house_pos > 0)
                book.rest(/*id=*/0, kHouseOwner, exchange::Side::Sell, new_price,
                          static_cast<exchange::Qty>(house_pos));
            it->second = new_price;
        } else {
            // Window closed: retire the ask to inert treasury. The shares stay
            // in the house account (so the ledger integrity invariant still
            // holds) but are withdrawn from the book -- no standing wall.
            book.withdraw_owner(kHouseOwner);
            const custody::Shares treasury = app_.retire_house(symbol);
            house_ask_price_.erase(it);
            if (treasury > 0) {
                treasury_[symbol] = treasury;
                log_line("underwriter " + symbol + " retired " + std::to_string(treasury) +
                         " shares to treasury at gw" + std::to_string(gameweek));
            }
        }
    }
}

void SeasonSimulator::deliver_results(std::uint32_t gameweek) {
    // Public information broadcast: fixtures in id order, bots in fleet order,
    // so every private belief-noise draw happens in a fixed sequence.
    const std::vector<custody::MatchResult> results = world_->results(gameweek);
    for (const custody::MatchResult& result : results) {
        const auto fixture = std::find_if(fixtures_.begin(), fixtures_.end(), [&](const custody::Fixture& f) {
            return f.fixture_id == result.fixture_id;
        });
        if (fixture == fixtures_.end()) continue;
        if (config_.recording != nullptr && result.final) {
            config_.recording->append(observer::match_result_event(clock_.now(), gameweek,
                                                                   fixture->home, fixture->away,
                                                                   result.home_goals,
                                                                   result.away_goals));
        }
        for (Bot& bot : bots_) bot.beliefs.update_from_result(*fixture, result);
        // The MM reads only the PUBLIC result (which clubs played, who they
        // are) to drive its match-window state machine -- never the score's
        // meaning, and never any ground truth.
        if (mm_ && result.final) mm_->engine->on_result(fixture->home, fixture->away);
    }
}

void SeasonSimulator::settle_gameweek_dividends(std::uint32_t gameweek, GameweekStats& stats,
                                                const std::vector<std::map<custody::Symbol, custody::Shares>>&
                                                    record_positions,
                                                const std::vector<std::map<custody::Symbol, custody::Shares>>&
                                                    human_record_positions,
                                                custody::Cents pool_before) {
    // An INDEPENDENT dividend oracle: per-share amounts recomputed here from
    // the public results and the formula config (via the shared
    // custody::dividend_per_share, not the engine's own member), applied to the
    // record-date holdings the harness tracked at lock time. Any mismatch with
    // what the real engine credited fails the season -- dividend correctness is
    // checked continuously.
    std::map<custody::Symbol, custody::Cents> dps;
    for (const custody::MatchResult& result : world_->results(gameweek)) {
        const auto fixture = std::find_if(fixtures_.begin(), fixtures_.end(), [&](const custody::Fixture& f) {
            return f.fixture_id == result.fixture_id;
        });
        if (fixture == fixtures_.end() || !result.final) continue;
        dps[fixture->home] = custody::dividend_per_share(config_.dividend_formula, result.home_goals,
                                                         result.away_goals);
        dps[fixture->away] = custody::dividend_per_share(config_.dividend_formula, result.away_goals,
                                                         result.home_goals);
    }

    // The closed-economy oracle mirrors DividendEngine::pay exactly: collect
    // every broker's short pay-in-lieu into the pool first (raising the balance
    // it will read), then pay longs from it -- in full if it covers the bill,
    // else a per-row pro-rata haircut floored the same way. Globals are summed
    // over ALL brokers (bots + MM) because the real engine's pool serves them
    // together. In the open economy every row is paid in full (no pool).
    const bool pool_funded = config_.economy.pool_funded_dividends;
    custody::Cents total_short_collected = 0;
    custody::Cents total_long_owed = 0;
    auto accumulate = [&](const std::map<custody::Symbol, custody::Shares>& positions) {
        for (const auto& [symbol, qty] : positions) {
            const auto it = dps.find(symbol);
            if (it == dps.end() || it->second <= 0) continue;
            const custody::Cents notional = custody::notional_cents(it->second, qty);
            if (qty < 0) {
                total_short_collected += -notional;
            } else if (qty > 0) {
                total_long_owed += notional;
            }
        }
    };
    if (pool_funded) {
        for (const auto& positions : record_positions) accumulate(positions);
        if (mm_) accumulate(mm_record_positions_);
        // Humans share the same pool, so the oracle's haircut denominator must
        // include their record-date rows or every verification below diverges.
        for (const auto& positions : human_record_positions) accumulate(positions);
    }
    const custody::Cents pool_after_shorts = pool_before + total_short_collected;
    const bool pay_full = total_long_owed <= pool_after_shorts;

    // The exact amount the engine moved for one record-date row (0 for a
    // zero-rate symbol; the full pay-in-lieu for a short; the full or
    // haircut amount for a long).
    auto paid_for = [&](custody::Cents dps_value, custody::Shares qty) -> custody::Cents {
        if (dps_value <= 0) return 0;
        const custody::Cents notional = custody::notional_cents(dps_value, qty);
        if (qty < 0 || !pool_funded || pay_full) return notional;
        return static_cast<custody::Cents>(static_cast<__int128>(notional) * pool_after_shorts /
                                           total_long_owed);
    };

    auto verify_and_record = [&](const std::map<custody::Symbol, custody::Shares>& positions,
                                 custody::Cents credited, custody::AccountId account,
                                 const std::string& who) {
        custody::Cents expected = 0;
        for (const auto& [symbol, qty] : positions) {
            const auto it = dps.find(symbol);
            if (it != dps.end()) expected += paid_for(it->second, qty);
        }
        if (credited != expected) {
            throw std::runtime_error("sim: dividend mismatch for " + who + " gw" +
                                     std::to_string(gameweek) + ": engine credited " +
                                     std::to_string(credited) + ", oracle expected " +
                                     std::to_string(expected));
        }
        if (config_.recording != nullptr) {
            // Recorded only AFTER the oracle check above passed, with the ACTUAL
            // amount moved (haircut included), so every dividend event mirrors
            // cents the real engine verifiably paid and the observer projections
            // reconcile to the ledger. record_positions is an ordered map:
            // deterministic.
            for (const auto& [symbol, qty] : positions) {
                const auto it = dps.find(symbol);
                if (it == dps.end() || it->second <= 0) continue;
                const custody::Cents amount = paid_for(it->second, qty);
                if (amount == 0) continue;
                config_.recording->append(observer::dividend_event(clock_.now(), gameweek, account,
                                                                   symbol, it->second, qty, amount));
            }
        }
    };

    for (std::size_t i = 0; i < bots_.size(); ++i) {
        Bot& bot = bots_[i];
        const custody::Cents before = bot.cash;
        sync_portfolio(bot);
        const custody::Cents credited = bot.cash - before;
        verify_and_record(record_positions[i], credited, bot.account_id, bot.spec.name);
        stats.dividends += credited;
    }

    // The market maker is a broker holding inventory through the lock, so it
    // earns dividends like anyone else -- verified against the same oracle and
    // fed to its engine so its P&L (2.6) and cash reconciliation stay exact.
    if (mm_) {
        const custody::Cents before = mm_->cash;
        mm_sync_portfolio();
        const custody::Cents credited = mm_->cash - before;
        verify_and_record(mm_record_positions_, credited, mm_->account_id, "MarketMaker");
        mm_->engine->on_dividend(credited);
        stats.dividends += credited;
    }

    // Humans hold through the same lock and are verified against the same
    // oracle; the per-account amounts are kept for the UI's result view.
    last_human_dividends_.clear();
    for (std::size_t h = 0; h < humans_.size(); ++h) {
        HumanParticipant& human = humans_[h];
        const custody::Cents before = human.cash;
        human_sync_portfolio(human);
        const custody::Cents credited = human.cash - before;
        verify_and_record(human_record_positions.at(h), credited, human.account_id, human.name);
        stats.dividends += credited;
        last_human_dividends_[human.account_id] = credited;
    }
}

void SeasonSimulator::start() {
    if (started_) return;
    started_ = true;
    server_thread_ = std::thread([this] { app_.server().run(); });
    record_initial_events();
    connect_and_sign_up_bots(app_.server().order_entry_ws_port());
    // The market maker signs up AFTER the bots (so bot account ids are the
    // same with or without it) and buys its opening inventory before any
    // gameweek trades.
    connect_and_sign_up_mm(app_.server().order_entry_ws_port());
    seed_market_maker();
    // The liquidator authenticates last (its reserved account is never a
    // broker, so this doesn't perturb bot/MM account ids either way).
    connect_and_authenticate_liquidator(app_.server().order_entry_ws_port());

    // The closed-economy baseline: total system cash right after funding, once
    // the seed IPO buys (conserving: cash moves buyer->house->pool) are done.
    // Every gameweek boundary must still equal this when pool-funded.
    initial_system_cash_ = app_.ledger().total_system_cash();
}

std::uint32_t SeasonSimulator::final_gameweek() const {
    return config_.max_gameweeks == 0 ? world_->total_gameweeks()
                                      : std::min(config_.max_gameweeks, world_->total_gameweeks());
}

void SeasonSimulator::begin_gameweek(std::uint32_t gw) {
    window_stats_ = GameweekStats{};
    window_stats_.gameweek = gw;
    current_stats_ = &window_stats_;
    current_gameweek_ = gw;

    // The underwriter steps its stabilization schedule at the quiet top
    // of the gameweek (before any trading), so its reprice/retire lands
    // strictly before the round's first bot order.
    underwriter_step(gw);
}

void SeasonSimulator::open_window(std::uint32_t gw) {
    begin_gameweek(gw);
    // The paced window trades at a fixed simulated instant one day before
    // kickoff; wall time paces the rounds (the controller's cadence) and the
    // sim clock only moves again at resolve. Headless run() instead steps
    // through the pre-match days itself.
    clock_.advance_to(kickoff_of(gw) - 86'400);
}

void SeasonSimulator::window_round(std::uint32_t gw) { trading_round(gw, /*reacting_to_results=*/false); }

void SeasonSimulator::resolve_gameweek(std::uint32_t gw) {
    const std::int64_t kickoff = kickoff_of(gw);

    // Lock: the scheduler takes the record-date snapshot; the harness
    // snapshots its own view of every participant's holdings for the oracle.
    clock_.advance_to(kickoff - 60);
    app_.scheduler().tick();
    std::vector<std::map<custody::Symbol, custody::Shares>> record_positions;
    record_positions.reserve(bots_.size());
    for (const Bot& bot : bots_) record_positions.push_back(bot.positions);
    if (mm_) mm_record_positions_ = mm_->positions;
    std::vector<std::map<custody::Symbol, custody::Shares>> human_record_positions;
    human_record_positions.reserve(humans_.size());
    for (const HumanParticipant& human : humans_) human_record_positions.push_back(human.positions);

    // Matches are played; results become public at the final whistle,
    // beliefs update, and an event-driven reaction round trades on it.
    clock_.advance_to(kickoff + config_.world.match_duration_s);
    deliver_results(gw);
    trading_round(gw, /*reacting_to_results=*/true);

    // Payout, then verify every credited cent against the oracle. The
    // pool balance is read BEFORE the payout tick: the closed-economy
    // oracle reconstructs the engine's haircut from it plus this
    // gameweek's short collections (see settle_gameweek_dividends).
    clock_.advance_to(kickoff + kPastPayoutOffsetS);
    const custody::Cents pool_before = app_.ledger().dividend_pool_balance();
    app_.scheduler().tick();
    settle_gameweek_dividends(gw, window_stats_, record_positions, human_record_positions, pool_before);
    // A dividend debit can itself push a short holder into breach
    // (2.5) -- act on it now rather than waiting for the next
    // gameweek's first trading round.
    process_liquidations();

    // The scrub bar's natural stop: gameweek N is fully
    // settled -- results delivered, every dividend paid and verified.
    if (config_.recording != nullptr) {
        config_.recording->append(observer::gameweek_boundary_event(
            clock_.now(), gw, app_.ledger().dividend_pool_balance()));
        capture_ledger_truth(gw, /*after_relegation=*/false);
    }

    // The closed-economy invariant:
    // Σ(all account cash) + pool is conserved through every fee and
    // dividend, so at each settled gameweek it must still equal the
    // baseline. Checked only in the closed economy (the open economy
    // mints unfunded dividend money each gameweek by design).
    if (config_.economy.pool_funded_dividends &&
        app_.ledger().total_system_cash() != initial_system_cash_) {
        cash_conserved_ = false;
    }

    // Sample the MM's inventory value and a market index for the
    // directional-exposure metric (their period changes are correlated
    // at the end). Inventory value only -- excluding cash/dividends --
    // so the signal is purely "how directional is its book".
    if (mm_) {
        custody::Cents mm_holdings = 0;
        for (const auto& [symbol, qty] : mm_->positions) {
            mm_holdings += custody::notional_cents(last_trade_.at(symbol), qty);
        }
        mm_holdings_samples_.push_back(mm_holdings);
        double index = 0.0;
        std::size_t n = 0;
        for (const auto& club : config_.clubs) {
            const exchange::Price open = custody::opening_price(club, config_.listing);
            if (open > 0) {
                index += static_cast<double>(last_trade_.at(club.symbol)) / static_cast<double>(open);
                ++n;
            }
        }
        market_index_samples_.push_back(n > 0 ? index / static_cast<double>(n) : 0.0);
    }

    window_stats_.closing_price = last_trade_;
    for (const auto& [symbol, book] : books_) window_stats_.resting_orders[symbol] = book.resting_order_count();
    std::ostringstream progress;
    progress << "gw" << gw << ": trades=" << window_stats_.trades << " volume=" << window_stats_.volume
             << " dividends=" << window_stats_.dividends;
    log_line(progress.str());
    current_stats_ = nullptr;
    per_gameweek_.push_back(std::move(window_stats_));
    gameweeks_resolved_ = gw;
}

SeasonReport SeasonSimulator::finish() {
    return finalize(gameweeks_resolved_, std::move(per_gameweek_));
}

SeasonReport SeasonSimulator::run() {
    try {
        start();
        const std::uint32_t last_gw = final_gameweek();
        for (std::uint32_t gw = 1; gw <= last_gw; ++gw) {
            begin_gameweek(gw);
            const std::int64_t kickoff = kickoff_of(gw);

            // Daily reassessment rounds before the gameweek locks.
            for (int day = config_.pre_match_trading_days; day >= 1; --day) {
                clock_.advance_to(kickoff - static_cast<std::int64_t>(day) * 86'400);
                trading_round(gw, /*reacting_to_results=*/false);
            }

            resolve_gameweek(gw);
        }
        return finish();
    } catch (...) {
        current_stats_ = nullptr;
        shutdown();
        throw;
    }
}

SeasonReport SeasonSimulator::finalize(std::uint32_t gameweeks_played,
                                       std::vector<GameweekStats> per_gameweek) {
    SeasonReport report;
    report.seed = config_.seed;
    report.gameweeks_played = gameweeks_played;
    report.per_gameweek = std::move(per_gameweek);
    report.closed_economy = config_.economy.pool_funded_dividends;
    report.cash_conserved = cash_conserved_;

    // The final table and the relegation set come from PUBLIC results only.
    std::vector<custody::MatchResult> all_results;
    for (std::uint32_t gw = 1; gw <= gameweeks_played; ++gw) {
        const auto gw_results = world_->results(gw);
        all_results.insert(all_results.end(), gw_results.begin(), gw_results.end());
    }
    report.final_table = league_table(fixtures_, all_results);
    if (config_.relegation_count > 0 && report.final_table.size() > config_.relegation_count) {
        for (std::size_t i = report.final_table.size() - config_.relegation_count;
             i < report.final_table.size(); ++i) {
            report.relegated.push_back(report.final_table[i].symbol);
        }
    }

    // The standing invariant, checked at the end of trading and BEFORE
    // relegation settlement -- the write-off deliberately retires relegated
    // shares without touching issuance, so those symbols stop balancing
    // by design once settled.
    report.ledger_integrity_ok = app_.ledger().integrity_ok();

    // Companion invariant: the margin engine's own bookkeeping
    // must agree with a raw ledger scan -- every real short the ledger shows
    // must be one the engine is tracking, to the cent.
    if (config_.margin && app_.margin_engine() != nullptr &&
        !custody::margin_consistency_check(app_.ledger(), *app_.margin_engine(), app_.price_cache())) {
        report.ledger_integrity_ok = false;
    }

    // The market maker's P&L, captured at the SAME pre-settlement
    // marks the identity below is proven against: session P&L (realized spread
    // + inventory mark + dividends) reconciles exactly to net worth minus
    // starting cash, so "how much money" always decomposes into "where from".
    if (mm_) {
        MarketMakerReport mm_report = mm_->engine->report(last_trade_);
        custody::Cents holdings = 0;
        for (const custody::Position& position : app_.ledger().all_nonzero_positions()) {
            if (position.account == mm_->account_id) {
                holdings += custody::notional_cents(last_trade_.at(position.symbol), position.qty);
            }
        }
        mm_report.final_cash = app_.ledger().cash(mm_->account_id);
        mm_report.final_net_worth = mm_report.final_cash + holdings;

        // Directional exposure: Pearson correlation of the MM's period P&L
        // (net-worth change) against the market's period return. Near zero for a
        // neutral provider; strongly positive if it was accidentally long-only.
        std::vector<double> holdings_delta, index_delta;
        for (std::size_t i = 1; i < mm_holdings_samples_.size(); ++i) {
            holdings_delta.push_back(
                static_cast<double>(mm_holdings_samples_[i] - mm_holdings_samples_[i - 1]));
            index_delta.push_back(market_index_samples_[i] - market_index_samples_[i - 1]);
        }
        mm_report.directional_exposure = pearson(holdings_delta, index_delta);
        report.market_maker = std::move(mm_report);
    }

    // Who holds relegated shares, read BEFORE settlement so the recording can
    // mirror what settle_relegation is about to do to each holder. Sorted:
    // all_nonzero_positions gives no ordering guarantee, and recorded event
    // order must be a pure function of the seed.
    std::vector<custody::Position> relegated_positions;
    if (config_.recording != nullptr && !report.relegated.empty()) {
        for (const custody::Position& position : app_.ledger().all_nonzero_positions()) {
            const bool relegated = std::find(report.relegated.begin(), report.relegated.end(),
                                             position.symbol) != report.relegated.end();
            if (relegated) relegated_positions.push_back(position);
        }
        std::sort(relegated_positions.begin(), relegated_positions.end(),
                  [](const custody::Position& a, const custody::Position& b) {
                      if (a.account != b.account) return a.account < b.account;
                      return a.symbol < b.symbol;
                  });
    }

    // Season end, on the real Phase 6 machinery: freeze the market, cash out
    // relegated holders at the final traded price, rank by net worth.
    app_.season_controller().freeze();
    app_.season_controller().settle_relegation(report.relegated, app_.price_cache());

    // Mirror the settlement into the recording: brokers were credited
    // qty x final price; the house's inventory was written off uncompensated.
    // The post-relegation ledger truth captured below is what proves
    // these events reproduce the real settlement to the cent.
    if (config_.recording != nullptr) {
        for (const custody::Position& position : relegated_positions) {
            const bool is_house = position.account == custody::HOUSE_ACCOUNT;
            const custody::Cents amount =
                is_house ? 0
                         : custody::notional_cents(app_.price_cache().last_price(position.symbol),
                                                   position.qty);
            config_.recording->append(observer::relegation_settlement_event(
                clock_.now(), gameweeks_played, position.account, position.symbol, position.qty,
                amount));
        }
        capture_ledger_truth(gameweeks_played, /*after_relegation=*/true);
    }

    // Surviving symbols must still balance after the write-off.
    for (const auto& check : app_.ledger().integrity_check_all()) {
        const bool was_relegated = std::find(report.relegated.begin(), report.relegated.end(),
                                             check.symbol) != report.relegated.end();
        if (!was_relegated && !check.balanced) report.ledger_integrity_ok = false;
    }

    const auto rows = app_.season_controller().leaderboard(app_.price_cache());
    for (const auto& row : rows) {
        if (mm_ && row.id == mm_->account_id) continue;  // the MM is reported separately (2.6)
        const auto bot = std::find_if(bots_.begin(), bots_.end(),
                                      [&](const Bot& b) { return b.account_id == row.id; });
        const bool is_human =
            std::any_of(humans_.begin(), humans_.end(),
                        [&](const HumanParticipant& h) { return h.account_id == row.id; });
        BotStanding standing;
        standing.name = row.broker_name;
        standing.archetype = bot != bots_.end() ? bot->spec.archetype : (is_human ? "human" : "");
        standing.cash = app_.ledger().cash(row.id);
        standing.net_worth = row.net_worth;
        report.leaderboard.push_back(std::move(standing));
    }
    std::sort(report.leaderboard.begin(), report.leaderboard.end(),
              [](const BotStanding& a, const BotStanding& b) {
                  if (a.net_worth != b.net_worth) return a.net_worth > b.net_worth;
                  return a.name < b.name;
              });

    report.treasury = treasury_;

    for (const GameweekStats& stats : report.per_gameweek) {
        report.total_trades += stats.trades;
        report.total_volume += stats.volume;
        report.total_dividends += stats.dividends;
    }

    shutdown();
    return report;
}

void SeasonSimulator::shutdown() {
    for (Bot& bot : bots_) {
        if (bot.client) bot.client->close();
    }
    for (HumanParticipant& human : humans_) {
        if (human.client) human.client->close();
    }
    if (mm_ && mm_->client) mm_->client->close();
    if (liquidation_ && liquidation_->client) liquidation_->client->close();
    app_.stop();
    if (server_thread_.joinable()) server_thread_.join();
}

SeasonSimulator::~SeasonSimulator() { shutdown(); }

void SeasonSimulator::log_line(const std::string& line) {
    if (config_.log != nullptr) (*config_.log) << line << "\n";
}

// --- the reproducibility artifact ----------------------------------------------

std::string SeasonReport::canonical() const {
    std::ostringstream out;
    out << "seed=" << seed << " gameweeks=" << gameweeks_played << "\n";
    out << "table:";
    for (const TableRow& row : final_table) {
        out << " " << row.symbol << "=" << row.points() << "/" << row.goal_difference() << "/"
            << row.goals_for;
    }
    out << "\nrelegated:";
    for (const custody::Symbol& symbol : relegated) out << " " << symbol;
    out << "\n";
    for (const GameweekStats& gw : per_gameweek) {
        out << "gw" << gw.gameweek << ": trades=" << gw.trades << " volume=" << gw.volume
            << " notional=" << gw.notional << " dividends=" << gw.dividends << " close={";
        for (const auto& [symbol, price] : gw.closing_price) out << symbol << ":" << price << ",";
        out << "} depth={";
        for (const auto& [symbol, count] : gw.resting_orders) out << symbol << ":" << count << ",";
        out << "}\n";
    }
    out << "leaderboard:\n";
    for (const BotStanding& standing : leaderboard) {
        out << "  " << standing.name << " (" << standing.archetype << ") cash=" << standing.cash
            << " net=" << standing.net_worth << "\n";
    }
    out << "totals: trades=" << total_trades << " volume=" << total_volume
        << " dividends=" << total_dividends << " integrity=" << (ledger_integrity_ok ? "ok" : "BROKEN")
        << " economy=" << (closed_economy ? (cash_conserved ? "conserved" : "BROKEN") : "open") << "\n";
    if (market_maker) out << market_maker->canonical();
    return out.str();
}

}  // namespace exchange::sim
