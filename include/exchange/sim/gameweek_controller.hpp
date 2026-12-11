#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "exchange/sim/season_simulator.hpp"

// The Phase 13 pacing state machine: converts SeasonSimulator's
// run-to-completion loop into a season a human advances one transition at a
// time.
//
//   PRE_SEASON --advance--> TRADING_WINDOW(gw) --advance--> RESOLVING(gw)
//        ^                        ^  |                            |
//        |                        |  bots trade on a wall-clock   | (automatic
//        |                        |  cadence; human trades via    |  batch)
//        |                        |  submit()/cancel()            v
//        |                        +------------------- TRADING_WINDOW(gw+1)
//        |                                        ... GW38 resolves ...
//        +-----------------------------------------------> SEASON_COMPLETE
//
// The critical property (plan 2.3): the ONLY exit from TRADING_WINDOW is an
// explicit advance() -- the season cannot move past a window on its own.
// RESOLVING runs as one batch inside the advance command, so it is externally
// visible only as the in-flight advance request.
//
// Threading: one orchestrator thread owns every SeasonSimulator call -- the
// lock-step protocol is single-threaded by construction. Other threads (HTTP
// io threads) talk to it exclusively through the mutex+condvar command queue;
// each command carries a promise the caller blocks on. That queue is the one
// new cross-thread seam and is a mandatory tsan gate.
namespace exchange::sim {

enum class SeasonPhase { PreSeason, TradingWindow, Resolving, SeasonComplete, Failed };

std::string to_string(SeasonPhase phase);

struct GameweekControllerConfig {
    int cadence_ms = 2000;  // wall-clock gap between bot rounds in an open window
    custody::Cents human_starting_cash = 200'000;  // the fixed £2,000 onboarding grant
};

class GameweekController {
public:
    GameweekController(SeasonSimulator& sim, GameweekControllerConfig config);
    ~GameweekController();

    GameweekController(const GameweekController&) = delete;
    GameweekController& operator=(const GameweekController&) = delete;

    // Spawns the orchestrator thread (which runs SeasonSimulator::start()
    // before processing any command). Commands posted earlier simply queue.
    void start();
    // Stops the loop and joins. Pending commands are abandoned (their futures
    // throw broken_promise, surfacing as errors to any blocked caller).
    void stop();

    SeasonPhase phase() const { return phase_.load(); }

    struct JoinOutcome {
        bool ok = false;
        std::string error;
        custody::AccountId account_id = custody::NO_ACCOUNT;
        custody::Cents starting_cash = 0;
    };
    struct SubmitOutcome {
        bool ok = false;          // false == phase/session error, not a trading reject
        std::string error;
        HumanOrderResult result;  // meaningful when ok
    };
    struct AdvanceOutcome {
        bool ok = false;
        std::string error;
        SeasonPhase phase = SeasonPhase::PreSeason;
        std::uint32_t gameweek = 0;
        nlohmann::json resolved;  // the resolve summary when this advance played a gameweek
    };

    // All four block until the orchestrator has processed the command.
    JoinOutcome join(const std::string& name);
    SubmitOutcome submit(custody::AccountId account, const OrderIntent& intent);
    SubmitOutcome cancel(custody::AccountId account, exchange::OrderId order_id);
    AdvanceOutcome advance();
    // The whole UI state as one JSON snapshot, assembled on the orchestrator
    // thread: phase, prices, this account's portfolio, leaderboard, and the
    // last resolve's result view.
    nlohmann::json state(custody::AccountId account);

private:
    void run_loop();
    void fail(const std::string& what);

    // Post a callable to the orchestrator queue and block on its result.
    // Exceptions inside the callable propagate to the caller; a queue
    // abandoned by stop() surfaces as broken_promise.
    template <typename F>
    auto call(F&& fn) -> decltype(fn());

    JoinOutcome do_join(const std::string& name);
    SubmitOutcome do_submit(custody::AccountId account, const OrderIntent& intent);
    SubmitOutcome do_cancel(custody::AccountId account, exchange::OrderId order_id);
    AdvanceOutcome do_advance();
    nlohmann::json do_state(custody::AccountId account);
    nlohmann::json build_resolve_summary(std::uint32_t gameweek);

    SeasonSimulator& sim_;
    GameweekControllerConfig config_;

    std::thread orchestrator_;
    std::atomic<SeasonPhase> phase_{SeasonPhase::PreSeason};
    std::atomic<bool> stopping_{false};

    // Orchestrator-thread-only state (commands run there).
    std::uint32_t gameweek_ = 0;  // the open (or just-resolved) gameweek
    // Cached at startup: the live server's acceptor is gone after the season
    // finishes (finish() stops the app), but the UI still asks for state.
    unsigned short market_data_port_ = 0;
    std::map<custody::AccountId, std::size_t> human_index_;
    nlohmann::json last_resolve_;  // result view of the most recent resolve
    SeasonReport report_;          // valid once phase == SeasonComplete
    bool have_report_ = false;
    std::string failure_;          // valid once phase == Failed

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> commands_;
    std::chrono::steady_clock::time_point next_round_{};
};

}  // namespace exchange::sim
