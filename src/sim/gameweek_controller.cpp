#include "exchange/sim/gameweek_controller.hpp"

#include <algorithm>
#include <utility>

namespace exchange::sim {

std::string to_string(SeasonPhase phase) {
    switch (phase) {
        case SeasonPhase::PreSeason: return "pre_season";
        case SeasonPhase::TradingWindow: return "trading_window";
        case SeasonPhase::Resolving: return "resolving";
        case SeasonPhase::SeasonComplete: return "season_complete";
        case SeasonPhase::Failed: return "failed";
    }
    return "unknown";
}

GameweekController::GameweekController(SeasonSimulator& sim, GameweekControllerConfig config)
    : sim_(sim), config_(config) {}

GameweekController::~GameweekController() { stop(); }

void GameweekController::start() {
    if (orchestrator_.joinable()) return;
    orchestrator_ = std::thread([this] { run_loop(); });
}

void GameweekController::stop() {
    if (stopping_.exchange(true)) {
        if (orchestrator_.joinable()) orchestrator_.join();
        return;
    }
    cv_.notify_all();
    if (orchestrator_.joinable()) orchestrator_.join();
    // Abandon anything still queued: destroying the wrapped packaged_tasks
    // breaks their promises, so blocked callers get an error, not a hang.
    std::lock_guard<std::mutex> lock(mutex_);
    commands_.clear();
}

template <typename F>
auto GameweekController::call(F&& fn) -> decltype(fn()) {
    using R = decltype(fn());
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(fn));
    std::future<R> future = task->get_future();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_.load()) throw std::runtime_error("controller stopped");
        commands_.push_back([task] { (*task)(); });
    }
    cv_.notify_all();
    return future.get();
}

void GameweekController::fail(const std::string& what) {
    failure_ = what;
    phase_.store(SeasonPhase::Failed);
}

void GameweekController::run_loop() {
    try {
        sim_.start();
        market_data_port_ = sim_.app().server().market_data_port();
    } catch (const std::exception& e) {
        fail(e.what());
        // Keep draining commands so callers get orderly "failed" answers
        // instead of hanging; the loop below handles that.
    }

    for (;;) {
        std::function<void()> command;
        bool round_due = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto ready = [this] { return stopping_.load() || !commands_.empty(); };
            if (phase_.load() == SeasonPhase::TradingWindow) {
                cv_.wait_until(lock, next_round_, ready);
            } else {
                cv_.wait_for(lock, std::chrono::milliseconds(200), ready);
            }
            if (stopping_.load()) break;
            if (!commands_.empty()) {
                command = std::move(commands_.front());
                commands_.pop_front();
            } else if (phase_.load() == SeasonPhase::TradingWindow &&
                       std::chrono::steady_clock::now() >= next_round_) {
                round_due = true;
                next_round_ = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(config_.cadence_ms);
            }
        }
        if (command) {
            command();  // exceptions land in the caller's future, not here
            continue;
        }
        if (round_due) {
            // The living market (plan 2.4): one full lock-step bot/MM round
            // per cadence tick. A protocol violation here is season-fatal.
            try {
                sim_.window_round(gameweek_);
            } catch (const std::exception& e) {
                fail(e.what());
            }
        }
    }
}

// --- public command wrappers ---------------------------------------------

GameweekController::JoinOutcome GameweekController::join(const std::string& name) {
    try {
        return call([this, name] { return do_join(name); });
    } catch (const std::exception& e) {
        JoinOutcome out;
        out.error = std::string("controller_unavailable: ") + e.what();
        return out;
    }
}

GameweekController::SubmitOutcome GameweekController::submit(custody::AccountId account,
                                                             const OrderIntent& intent) {
    // Fast-path phase gate so an order sent mid-resolve is rejected rather
    // than queued into the NEXT window behind the resolve command (the
    // authoritative re-check still runs on the orchestrator thread).
    if (phase_.load() != SeasonPhase::TradingWindow) {
        SubmitOutcome out;
        out.error = "market_closed";
        return out;
    }
    try {
        return call([this, account, intent] { return do_submit(account, intent); });
    } catch (const std::exception& e) {
        SubmitOutcome out;
        out.error = std::string("controller_unavailable: ") + e.what();
        return out;
    }
}

GameweekController::SubmitOutcome GameweekController::cancel(custody::AccountId account,
                                                             exchange::OrderId order_id) {
    if (phase_.load() != SeasonPhase::TradingWindow) {
        SubmitOutcome out;
        out.error = "market_closed";
        return out;
    }
    try {
        return call([this, account, order_id] { return do_cancel(account, order_id); });
    } catch (const std::exception& e) {
        SubmitOutcome out;
        out.error = std::string("controller_unavailable: ") + e.what();
        return out;
    }
}

GameweekController::AdvanceOutcome GameweekController::advance() {
    try {
        return call([this] { return do_advance(); });
    } catch (const std::exception& e) {
        AdvanceOutcome out;
        out.error = std::string("controller_unavailable: ") + e.what();
        out.phase = phase_.load();
        return out;
    }
}

nlohmann::json GameweekController::state(custody::AccountId account) {
    try {
        return call([this, account] { return do_state(account); });
    } catch (const std::exception& e) {
        return nlohmann::json{{"phase", to_string(phase_.load())},
                              {"error", std::string("controller_unavailable: ") + e.what()}};
    }
}

// --- orchestrator-thread command bodies -----------------------------------

GameweekController::JoinOutcome GameweekController::do_join(const std::string& name) {
    JoinOutcome out;
    const SeasonPhase phase = phase_.load();
    if (phase == SeasonPhase::SeasonComplete || phase == SeasonPhase::Failed) {
        out.error = phase == SeasonPhase::Failed ? "season_failed" : "season_complete";
        return out;
    }
    const std::size_t index = sim_.human_join(name, config_.human_starting_cash);
    out.account_id = sim_.human_account(index);
    human_index_[out.account_id] = index;
    out.starting_cash = config_.human_starting_cash;
    out.ok = true;
    return out;
}

GameweekController::SubmitOutcome GameweekController::do_submit(custody::AccountId account,
                                                                const OrderIntent& intent) {
    SubmitOutcome out;
    if (phase_.load() != SeasonPhase::TradingWindow) {
        out.error = "market_closed";
        return out;
    }
    auto it = human_index_.find(account);
    if (it == human_index_.end()) {
        out.error = "unknown_account";
        return out;
    }
    out.result = sim_.human_submit(it->second, intent);
    out.ok = true;
    return out;
}

GameweekController::SubmitOutcome GameweekController::do_cancel(custody::AccountId account,
                                                                exchange::OrderId order_id) {
    SubmitOutcome out;
    if (phase_.load() != SeasonPhase::TradingWindow) {
        out.error = "market_closed";
        return out;
    }
    auto it = human_index_.find(account);
    if (it == human_index_.end()) {
        out.error = "unknown_account";
        return out;
    }
    out.result.accepted = sim_.human_cancel(it->second, order_id);
    if (!out.result.accepted) out.result.reject_reason = "unknown_order";
    out.ok = true;
    return out;
}

GameweekController::AdvanceOutcome GameweekController::do_advance() {
    AdvanceOutcome out;
    switch (phase_.load()) {
        case SeasonPhase::PreSeason: {
            if (sim_.final_gameweek() == 0) {
                report_ = sim_.finish();
                have_report_ = true;
                phase_.store(SeasonPhase::SeasonComplete);
                out.ok = true;
                break;
            }
            gameweek_ = 1;
            sim_.open_window(gameweek_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                next_round_ = std::chrono::steady_clock::now();
            }
            phase_.store(SeasonPhase::TradingWindow);
            out.ok = true;
            break;
        }
        case SeasonPhase::TradingWindow: {
            phase_.store(SeasonPhase::Resolving);
            sim_.resolve_gameweek(gameweek_);
            last_resolve_ = build_resolve_summary(gameweek_);
            out.resolved = last_resolve_;
            if (gameweek_ >= sim_.final_gameweek()) {
                report_ = sim_.finish();
                have_report_ = true;
                phase_.store(SeasonPhase::SeasonComplete);
            } else {
                ++gameweek_;
                sim_.open_window(gameweek_);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    next_round_ = std::chrono::steady_clock::now();
                }
                phase_.store(SeasonPhase::TradingWindow);
            }
            out.ok = true;
            break;
        }
        case SeasonPhase::Resolving:  // unreachable: resolve runs inside this command
        case SeasonPhase::SeasonComplete:
        case SeasonPhase::Failed:
            out.error = phase_.load() == SeasonPhase::Failed ? "season_failed" : "season_complete";
            break;
    }
    out.phase = phase_.load();
    out.gameweek = gameweek_;
    return out;
}

nlohmann::json GameweekController::build_resolve_summary(std::uint32_t gameweek) {
    nlohmann::json out;
    out["gameweek"] = gameweek;
    nlohmann::json results = nlohmann::json::array();
    const std::vector<custody::Fixture> fixtures = sim_.world().fixtures();
    for (const custody::MatchResult& result : sim_.world().results(gameweek)) {
        if (!result.final) continue;
        const auto fixture =
            std::find_if(fixtures.begin(), fixtures.end(),
                         [&](const custody::Fixture& f) { return f.fixture_id == result.fixture_id; });
        if (fixture == fixtures.end()) continue;
        results.push_back({{"home", fixture->home},
                           {"away", fixture->away},
                           {"home_goals", result.home_goals},
                           {"away_goals", result.away_goals}});
    }
    out["results"] = results;
    nlohmann::json dividends = nlohmann::json::object();
    for (const auto& [account, cents] : sim_.last_human_dividends()) {
        dividends[std::to_string(account)] = cents;
    }
    out["human_dividends"] = dividends;
    out["pool"] = sim_.app().ledger().dividend_pool_balance();
    return out;
}

nlohmann::json GameweekController::do_state(custody::AccountId account) {
    nlohmann::json out;
    const SeasonPhase phase = phase_.load();
    out["phase"] = to_string(phase);
    out["gameweek"] = gameweek_;
    out["total_gameweeks"] = sim_.final_gameweek();
    // The sim binds OS-assigned ports, so the browser learns the public
    // market-data feed's address from here rather than a hardcoded 9001
    // (cached at startup: the acceptor is gone once the season finishes).
    out["market_data_port"] = market_data_port_;
    if (phase == SeasonPhase::Failed) out["failure"] = failure_;

    nlohmann::json prices = nlohmann::json::object();
    for (const auto& [symbol, price] : sim_.last_trades()) prices[symbol] = price;
    out["prices"] = prices;

    // Top of book per symbol: the price a holding sells at (bid) or a short
    // buys back at (ask) right now, and the source for the form's autofill.
    const auto book = sim_.top_of_book();
    nlohmann::json book_json = nlohmann::json::object();
    for (const auto& [symbol, top] : book) {
        book_json[symbol] = {{"bid", top.bid}, {"ask", top.ask}};
    }
    out["book"] = book_json;

    // The open gameweek's fixture list (empty outside a window).
    nlohmann::json fixtures = nlohmann::json::array();
    if (phase == SeasonPhase::TradingWindow) {
        for (const custody::Fixture& fixture : sim_.world().fixtures()) {
            if (fixture.gameweek == gameweek_) {
                fixtures.push_back({{"home", fixture.home}, {"away", fixture.away}});
            }
        }
    }
    out["fixtures"] = fixtures;

    // This account's portfolio, straight from the authoritative ledger (the
    // controller runs on the orchestrator thread, the ledger is mutex-guarded).
    const auto member = human_index_.find(account);
    if (member != human_index_.end()) {
        const custody::Cents cash = sim_.app().ledger().cash(account);
        custody::Cents holdings = 0;
        const auto avg_costs = sim_.human_avg_costs(member->second);
        nlohmann::json positions = nlohmann::json::array();
        for (const custody::Position& position : sim_.app().ledger().all_nonzero_positions()) {
            if (position.account != account) continue;
            const auto price_it = sim_.last_trades().find(position.symbol);
            const exchange::Price price = price_it == sim_.last_trades().end() ? 0 : price_it->second;
            const custody::Cents value = custody::notional_cents(price, position.qty);
            holdings += value;
            // "Bought for" (avg entry) and "can be closed at" now: a long sells
            // into the bid, a short buys back at the ask. Fall back to last
            // price when that side of the book is empty.
            const auto avg_it = avg_costs.find(position.symbol);
            const custody::Cents avg_cost = avg_it == avg_costs.end() ? 0 : avg_it->second;
            const auto book_it = book.find(position.symbol);
            exchange::Price close_price = price;
            if (book_it != book.end()) {
                const exchange::Price side = position.qty > 0 ? book_it->second.bid : book_it->second.ask;
                if (side > 0) close_price = side;
            }
            positions.push_back({{"symbol", position.symbol},
                                 {"qty", position.qty},
                                 {"last_price", price},
                                 {"avg_cost", avg_cost},
                                 {"close_price", close_price},
                                 {"value", value}});
        }
        nlohmann::json open_orders = nlohmann::json::array();
        for (const auto& [id, order] : sim_.human_open_orders(member->second)) {
            open_orders.push_back({{"order_id", id},
                                   {"symbol", order.symbol},
                                   {"side", order.side == exchange::Side::Buy ? "buy" : "sell"},
                                   {"price", order.price},
                                   {"remaining", order.remaining}});
        }
        nlohmann::json portfolio;
        portfolio["cash"] = cash;
        portfolio["holdings_value"] = holdings;
        portfolio["net_worth"] = cash + holdings;
        portfolio["positions"] = positions;
        portfolio["open_orders"] = open_orders;
        out["portfolio"] = portfolio;
        const auto dividend = sim_.last_human_dividends().find(account);
        out["last_dividend"] = dividend == sim_.last_human_dividends().end() ? 0 : dividend->second;
    }

    nlohmann::json leaderboard = nlohmann::json::array();
    for (const auto& row : sim_.app().season_controller().leaderboard(sim_.app().price_cache())) {
        leaderboard.push_back({{"account_id", row.id},
                               {"name", row.broker_name},
                               {"net_worth", row.net_worth},
                               {"you", row.id == account}});
    }
    out["leaderboard"] = leaderboard;
    out["last_resolve"] = last_resolve_.is_null() ? nlohmann::json() : last_resolve_;
    return out;
}

}  // namespace exchange::sim
