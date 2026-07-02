#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <boost/asio.hpp>

#include "exchange/app/application.hpp"
#include "exchange/custody/config.hpp"
#include "exchange/sim/archetypes.hpp"
#include "exchange/sim/belief_model.hpp"
#include "exchange/sim/gateway_client.hpp"
#include "exchange/sim/league_table.hpp"
#include "exchange/sim/random.hpp"
#include "exchange/sim/shadow_book.hpp"
#include "exchange/sim/simulated_clock.hpp"
#include "exchange/sim/strategy_policy.hpp"
#include "exchange/sim/synthetic_world.hpp"
#include "exchange/sim/valuation_model.hpp"

// The Phase 7 orchestrator (plan 2.4): one SimulatedClock, one synthetic
// world, N broker bots, and the REAL Phase 1-6 stack in between -- a real
// Application (engine, gateway, custody ledger, house, dividend scheduler),
// fed simulated time and simulated results it cannot distinguish from
// production input.
//
// Determinism (plan 3.4 / success criterion 2) comes from three disciplines:
//   1. every random draw derives from the master seed (SeedTree);
//   2. bots act in LOCK-STEP -- one action in flight at a time, in a fixed
//      bot order, so per-symbol arrival order at the engine is a pure
//      function of the seed;
//   3. every message is accounted for -- the shadow books predict the exact
//      fill sequence of every order, so the harness always knows how many
//      frames to read from which socket (exact blocking reads, no timeouts,
//      no sleeps), and the actor's maker-before-taker delivery order plus
//      per-connection strand FIFO guarantee those frames have landed.
// Every predicted fill is also VALIDATED against the real one, so a full
// simulated season doubles as a continuous differential test of the exchange.
namespace exchange::sim {

struct SeasonConfig {
    std::vector<custody::ClubConfig> clubs;   // even count >= 2 (round-robin)
    custody::ListingParams listing;
    custody::DividendFormula dividend_formula;
    WorldConfig world;

    std::uint64_t seed = 42;
    std::size_t bot_count = 12;
    std::optional<std::string> only_archetype;  // single-archetype sanity runs (plan 2.5)
    std::uint32_t max_gameweeks = 0;            // 0 == the world's full season
    int pre_match_trading_days = 4;             // daily reassessment rounds before each lock
    int tape_lookback_rounds = 5;               // window for MarketObservation::recent_return
    std::size_t relegation_count = 3;
    std::size_t io_threads = 2;
    std::string db_path;      // "" == in-memory store
    bool verbose = false;     // per-decision reasoning log (plan 4.2)
    std::ostream* log = nullptr;  // progress + reasoning sink; null == silent
};

struct GameweekStats {
    std::uint32_t gameweek = 0;
    std::uint64_t trades = 0;
    std::int64_t volume = 0;         // shares
    custody::Cents notional = 0;     // cents exchanged
    custody::Cents dividends = 0;    // cents credited at this gameweek's payout
    std::map<custody::Symbol, exchange::Price> closing_price;
    // Resting orders per symbol at the gameweek close (house + bots), from the
    // shadow books -- the degenerate-market health metric (plan 2.5).
    std::map<custody::Symbol, std::size_t> resting_orders;
};

struct BotStanding {
    std::string name;
    std::string archetype;
    custody::Cents cash = 0;
    custody::Cents net_worth = 0;
};

struct SeasonReport {
    std::uint64_t seed = 0;
    std::uint32_t gameweeks_played = 0;
    std::vector<TableRow> final_table;
    std::vector<custody::Symbol> relegated;
    std::vector<GameweekStats> per_gameweek;
    std::vector<BotStanding> leaderboard;  // net worth desc, name asc on ties
    std::uint64_t total_trades = 0;
    std::int64_t total_volume = 0;
    custody::Cents total_dividends = 0;
    bool ledger_integrity_ok = false;

    // The whole report as one deterministic string -- the byte-for-byte
    // reproducibility artifact (success criterion 2). Built exclusively from
    // ordered containers.
    std::string canonical() const;
};

class SeasonSimulator {
public:
    explicit SeasonSimulator(SeasonConfig config);
    ~SeasonSimulator();

    SeasonSimulator(const SeasonSimulator&) = delete;
    SeasonSimulator& operator=(const SeasonSimulator&) = delete;

    // Simulates the season end to end and returns the report. One shot: build
    // a fresh SeasonSimulator per run.
    SeasonReport run();

private:
    struct Bot {
        BotSpec spec;
        BeliefModel beliefs;
        ValuationModel valuation;
        std::mt19937_64 policy_rng;
        std::unique_ptr<GatewayBotClient> client;
        custody::AccountId account_id = custody::NO_ACCOUNT;
        // Tracked account state; re-synced from every portfolio frame.
        custody::Cents cash = 0;
        std::map<custody::Symbol, custody::Shares> positions;
        std::map<exchange::OrderId, OpenOrder> open_orders;  // ordered => deterministic views
    };

    struct OrderRecord {
        std::size_t bot;
        custody::Symbol symbol;
        exchange::Side side;
    };

    // --- setup ---
    void connect_and_sign_up_bots(unsigned short port);

    // --- the lock-step turn protocol ---
    void trading_round(std::uint32_t gameweek, bool reacting_to_results);
    void take_turn(std::size_t bot_index, const TickContext& ctx);
    void execute_cancels(Bot& bot, const std::vector<exchange::OrderId>& cancels);
    void execute_order(std::size_t bot_index, const OrderIntent& intent);
    // Clamp an intent to the shell's discipline (cash cover for buys, shadow
    // availability for sells, engine bounds). Returns qty 0 when not viable.
    OrderIntent clamp_intent(const Bot& bot, const OrderIntent& intent) const;
    void sync_portfolio(Bot& bot);  // get_portfolio round trip (the fence)
    void apply_portfolio_frame(Bot& bot, const nlohmann::json& frame);
    void read_maker_fill(std::size_t maker_index, exchange::OrderId maker_order_id,
                         exchange::OrderId taker_order_id, exchange::Price price, exchange::Qty qty);
    void record_trade(const custody::Symbol& symbol, exchange::Price price, exchange::Qty qty);
    void reduce_open_order(Bot& bot, exchange::OrderId id, exchange::Qty qty);

    // --- per-bot views ---
    std::vector<MarketObservation> build_observations(const Bot& bot, std::uint32_t gameweek) const;
    AccountView build_account_view(const Bot& bot) const;

    // --- season phases ---
    std::int64_t kickoff_of(std::uint32_t gameweek) const;
    void deliver_results(std::uint32_t gameweek);
    void settle_gameweek_dividends(
        std::uint32_t gameweek, GameweekStats& stats,
        const std::vector<std::map<custody::Symbol, custody::Shares>>& record_positions);
    SeasonReport finalize(std::uint32_t gameweeks_played, std::vector<GameweekStats> per_gameweek);
    void shutdown();  // idempotent: close clients, stop the app, join the server

    void log_line(const std::string& line);

    SeasonConfig config_;
    SeedTree seeds_;
    SimulatedClock clock_;
    SyntheticWorldSimulator world_;
    server::app::Application app_;
    std::thread server_thread_;
    boost::asio::io_context client_io_;

    std::vector<Bot> bots_;
    std::map<custody::Symbol, ShadowBook> books_;
    std::map<custody::Symbol, exchange::Price> last_trade_;
    std::map<custody::Symbol, std::deque<exchange::Price>> tape_history_;
    std::unordered_map<exchange::OrderId, OrderRecord> order_records_;
    // Next fixture per club (kickoff, opponent, home?), maintained per round
    // from the world's public fixture list.
    std::vector<custody::Fixture> fixtures_;

    std::int64_t tick_counter_ = 0;
    GameweekStats* current_stats_ = nullptr;  // where record_trade accumulates
};

}  // namespace exchange::sim
