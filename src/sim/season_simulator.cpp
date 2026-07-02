#include "exchange/sim/season_simulator.hpp"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "exchange/custody/listing_book.hpp"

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
    return app;
}

// The season clock starts comfortably before gameweek 1's first trading day.
std::int64_t season_start(const SeasonConfig& config) {
    return config.world.first_kickoff_epoch_s -
           (static_cast<std::int64_t>(config.pre_match_trading_days) + 1) * 86'400;
}

}  // namespace

SeasonSimulator::SeasonSimulator(SeasonConfig config)
    : config_(std::move(config)),
      seeds_(config_.seed),
      clock_(season_start(config_)),
      world_(config_.clubs, seeds_.world(), config_.world, clock_.fn()),
      app_(make_app_config(config_), world_, clock_.fn()) {
    fixtures_ = world_.fixtures();

    // Seed the shadow books and the tape with the listing itself: the house's
    // full IPO inventory rests at the opening price (wire id learned from the
    // first fill against it), and the tape starts at the opening price -- the
    // exact state the real Application just built.
    for (const auto& club : config_.clubs) {
        const custody::Shares shares = custody::total_shares(club, config_.listing);
        const exchange::Price open = custody::opening_price(club, config_.listing);
        books_[club.symbol].rest(/*id=*/0, kHouseOwner, exchange::Side::Sell, open, shares);
        last_trade_[club.symbol] = open;
        tape_history_[club.symbol] = {};
    }
}

void SeasonSimulator::connect_and_sign_up_bots(unsigned short port) {
    std::vector<BotSpec> fleet =
        make_bot_fleet(config_.bot_count, config_.clubs, seeds_, config_.only_archetype);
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
        bots_.push_back(std::move(bot));
    }
}

// --- per-bot views -----------------------------------------------------------

std::vector<MarketObservation> SeasonSimulator::build_observations(const Bot& bot,
                                                                   std::uint32_t gameweek) const {
    // Iterates the configured club list -- a FIXED order, never a hash map --
    // so every bot sees the same symbols in the same sequence every turn.
    const std::uint32_t last_gw =
        config_.max_gameweeks == 0 ? world_.total_gameweeks()
                                   : std::min(config_.max_gameweeks, world_.total_gameweeks());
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
    for (std::size_t i = 0; i < bots_.size(); ++i) take_turn(i, ctx);
}

void SeasonSimulator::take_turn(std::size_t bot_index, const TickContext& ctx) {
    Bot& bot = bots_[bot_index];
    const auto observations = build_observations(bot, ctx.gameweek);
    const AccountView view = build_account_view(bot);
    Decision decision = bot.spec.policy->decide(ctx, observations, view, bot.policy_rng);

    if (!decision.cancels.empty()) execute_cancels(bot, decision.cancels);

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
        execute_order(bot_index, intent);
    }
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
        out.qty = std::min(out.qty, view.sellable(out.symbol));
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

    // The shell pre-validated everything the gateway/engine could reject, so
    // anything but an ack here is a real defect -- fail the season loudly.
    nlohmann::json ack = bot.client->expect("ack", bot.spec.name + " submitting on " + intent.symbol);
    const auto order_id = ack.at("order_id").get<exchange::OrderId>();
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
            if (order_records_.count(counterparty) != 0) {
                throw std::runtime_error("sim: house-inventory fill counterparty is a bot order");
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
        record_trade(intent.symbol, fill.price, fill.qty);

        if (!self_trade && fill.maker_owner != kHouseOwner) {
            read_maker_fill(static_cast<std::size_t>(fill.maker_owner), fill.maker_id, order_id, fill.price,
                            fill.qty);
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
                                   exchange::Qty qty) {
    last_trade_[symbol] = price;
    if (current_stats_ != nullptr) {
        current_stats_->trades += 1;
        current_stats_->volume += qty;
        current_stats_->notional += custody::notional_cents(price, qty);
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

// --- season phases -------------------------------------------------------------

std::int64_t SeasonSimulator::kickoff_of(std::uint32_t gameweek) const {
    return config_.world.first_kickoff_epoch_s +
           static_cast<std::int64_t>(gameweek - 1) * config_.world.gameweek_spacing_s;
}

void SeasonSimulator::deliver_results(std::uint32_t gameweek) {
    // Public information broadcast: fixtures in id order, bots in fleet order,
    // so every private belief-noise draw happens in a fixed sequence.
    const std::vector<custody::MatchResult> results = world_.results(gameweek);
    for (const custody::MatchResult& result : results) {
        const auto fixture = std::find_if(fixtures_.begin(), fixtures_.end(), [&](const custody::Fixture& f) {
            return f.fixture_id == result.fixture_id;
        });
        if (fixture == fixtures_.end()) continue;
        for (Bot& bot : bots_) bot.beliefs.update_from_result(*fixture, result);
    }
}

void SeasonSimulator::settle_gameweek_dividends(std::uint32_t gameweek, GameweekStats& stats,
                                                const std::vector<std::map<custody::Symbol, custody::Shares>>&
                                                    record_positions) {
    // An INDEPENDENT dividend oracle: per-share amounts recomputed here from
    // the public results and the formula config (not by calling the engine's
    // own dividend_per_share), applied to the record-date holdings the harness
    // tracked at lock time. Any mismatch with what the real engine credited
    // fails the season -- dividend correctness is checked continuously.
    std::map<custody::Symbol, custody::Cents> dps;
    for (const custody::MatchResult& result : world_.results(gameweek)) {
        const auto fixture = std::find_if(fixtures_.begin(), fixtures_.end(), [&](const custody::Fixture& f) {
            return f.fixture_id == result.fixture_id;
        });
        if (fixture == fixtures_.end() || !result.final) continue;
        auto per_share = [&](int goals_for, int goals_against) {
            const custody::DividendFormula& f = config_.dividend_formula;
            custody::Cents amount = goals_for > goals_against  ? f.win_base
                                    : goals_for == goals_against ? f.draw_base
                                                                 : f.loss_base;
            amount += f.goal_bonus * static_cast<custody::Cents>(goals_for);
            if (goals_against == 0) amount += f.clean_sheet_bonus;
            return amount < 0 ? 0 : amount;
        };
        dps[fixture->home] = per_share(result.home_goals, result.away_goals);
        dps[fixture->away] = per_share(result.away_goals, result.home_goals);
    }

    for (std::size_t i = 0; i < bots_.size(); ++i) {
        Bot& bot = bots_[i];
        custody::Cents expected = 0;
        for (const auto& [symbol, qty] : record_positions[i]) {
            auto it = dps.find(symbol);
            if (it != dps.end()) expected += it->second * qty;
        }
        const custody::Cents before = bot.cash;
        sync_portfolio(bot);
        const custody::Cents credited = bot.cash - before;
        if (credited != expected) {
            throw std::runtime_error("sim: dividend mismatch for " + bot.spec.name + " gw" +
                                     std::to_string(gameweek) + ": engine credited " +
                                     std::to_string(credited) + ", oracle expected " +
                                     std::to_string(expected));
        }
        stats.dividends += credited;
    }
}

SeasonReport SeasonSimulator::run() {
    server_thread_ = std::thread([this] { app_.server().run(); });
    try {
        connect_and_sign_up_bots(app_.server().order_entry_ws_port());

        const std::uint32_t last_gw =
            config_.max_gameweeks == 0 ? world_.total_gameweeks()
                                       : std::min(config_.max_gameweeks, world_.total_gameweeks());

        std::vector<GameweekStats> per_gameweek;
        for (std::uint32_t gw = 1; gw <= last_gw; ++gw) {
            GameweekStats stats;
            stats.gameweek = gw;
            current_stats_ = &stats;
            const std::int64_t kickoff = kickoff_of(gw);

            // Daily reassessment rounds before the gameweek locks (plan 2.4:
            // the book must not go dead between news).
            for (int day = config_.pre_match_trading_days; day >= 1; --day) {
                clock_.advance_to(kickoff - static_cast<std::int64_t>(day) * 86'400);
                trading_round(gw, /*reacting_to_results=*/false);
            }

            // Lock: the scheduler takes the record-date snapshot; the harness
            // snapshots its own view of every bot's holdings for the oracle.
            clock_.advance_to(kickoff - 60);
            app_.scheduler().tick();
            std::vector<std::map<custody::Symbol, custody::Shares>> record_positions;
            record_positions.reserve(bots_.size());
            for (const Bot& bot : bots_) record_positions.push_back(bot.positions);

            // Matches are played; results become public at the final whistle,
            // beliefs update, and an event-driven reaction round trades on it.
            clock_.advance_to(kickoff + config_.world.match_duration_s);
            deliver_results(gw);
            trading_round(gw, /*reacting_to_results=*/true);

            // Payout, then verify every credited cent against the oracle.
            clock_.advance_to(kickoff + kPastPayoutOffsetS);
            app_.scheduler().tick();
            settle_gameweek_dividends(gw, stats, record_positions);

            stats.closing_price = last_trade_;
            for (const auto& [symbol, book] : books_) stats.resting_orders[symbol] = book.resting_order_count();
            std::ostringstream progress;
            progress << "gw" << gw << ": trades=" << stats.trades << " volume=" << stats.volume
                     << " dividends=" << stats.dividends;
            log_line(progress.str());
            current_stats_ = nullptr;
            per_gameweek.push_back(std::move(stats));
        }
        return finalize(last_gw, std::move(per_gameweek));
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

    // The final table and the relegation set come from PUBLIC results only.
    std::vector<custody::MatchResult> all_results;
    for (std::uint32_t gw = 1; gw <= gameweeks_played; ++gw) {
        const auto gw_results = world_.results(gw);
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
    // shares without touching issuance (D51), so those symbols stop balancing
    // by design once settled.
    report.ledger_integrity_ok = app_.ledger().integrity_ok();

    // Season end, on the real Phase 6 machinery: freeze the market, cash out
    // relegated holders at the final traded price, rank by net worth.
    app_.season_controller().freeze();
    app_.season_controller().settle_relegation(report.relegated, app_.price_cache());

    // Surviving symbols must still balance after the write-off.
    for (const auto& check : app_.ledger().integrity_check_all()) {
        const bool was_relegated = std::find(report.relegated.begin(), report.relegated.end(),
                                             check.symbol) != report.relegated.end();
        if (!was_relegated && !check.balanced) report.ledger_integrity_ok = false;
    }

    const auto rows = app_.season_controller().leaderboard(app_.price_cache());
    for (const auto& row : rows) {
        const auto bot = std::find_if(bots_.begin(), bots_.end(),
                                      [&](const Bot& b) { return b.account_id == row.id; });
        BotStanding standing;
        standing.name = row.broker_name;
        standing.archetype = bot != bots_.end() ? bot->spec.archetype : "";
        standing.cash = app_.ledger().cash(row.id);
        standing.net_worth = row.net_worth;
        report.leaderboard.push_back(std::move(standing));
    }
    std::sort(report.leaderboard.begin(), report.leaderboard.end(),
              [](const BotStanding& a, const BotStanding& b) {
                  if (a.net_worth != b.net_worth) return a.net_worth > b.net_worth;
                  return a.name < b.name;
              });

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
        << "\n";
    return out.str();
}

}  // namespace exchange::sim
