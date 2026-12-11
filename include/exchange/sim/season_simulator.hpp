#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <boost/asio.hpp>

#include "exchange/app/application.hpp"
#include "exchange/custody/config.hpp"
#include "exchange/custody/liquidation_executor.hpp"
#include "exchange/observer/season_recording.hpp"
#include "exchange/sim/archetypes.hpp"
#include "exchange/sim/belief_model.hpp"
#include "exchange/sim/gateway_client.hpp"
#include "exchange/sim/league_table.hpp"
#include "exchange/sim/market_maker.hpp"
#include "exchange/sim/random.hpp"
#include "exchange/sim/shadow_book.hpp"
#include "exchange/sim/simulated_clock.hpp"
#include "exchange/sim/strategy_policy.hpp"
#include "exchange/sim/synthetic_world.hpp"
#include "exchange/sim/valuation_model.hpp"
#include "exchange/sim/world_source.hpp"

// The season orchestrator: one SimulatedClock, one synthetic
// world, N broker bots, and the REAL Phase 1-6 stack in between -- a real
// Application (engine, gateway, custody ledger, house, dividend scheduler),
// fed simulated time and simulated results it cannot distinguish from
// production input.
//
// Determinism comes from three disciplines:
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

// Ground truth captured straight from the live production machinery at a
// recording boundary -- what the REAL ledger/leaderboard said at that exact
// moment. The capstone test replays the recording's projections up to
// `sequence` and requires equality.
struct LedgerTruth {
    std::uint32_t gameweek = 0;
    bool after_relegation = false;
    std::uint64_t sequence = 0;  // recording sequence this truth corresponds to
    std::vector<server::app::LeaderboardEntry> leaderboard;      // production computation
    std::vector<custody::Position> positions;                    // all nonzero, sorted
    std::vector<std::pair<custody::AccountId, custody::Cents>> cash;  // house + bots, by id
};

struct SeasonConfig {
    std::vector<custody::ClubConfig> clubs;   // even count >= 2 (round-robin)
    custody::ListingParams listing;
    custody::DividendFormula dividend_formula;
    WorldConfig world;

    // Real-season replay (Phase 13). When real_fixtures is non-empty, the
    // harness replays these fixtures + real_results (e.g. the 2024/25 Premier
    // League) through a RealWorldProvider instead of generating a synthetic
    // Elo season -- total gameweeks come from the data, and bots price the real
    // clubs off last-season points + their own disagreement, reacting to real
    // results as they land. Empty (default) == the synthetic world, so every
    // prior test and season_sim run is byte-for-byte unaffected.
    std::vector<custody::Fixture> real_fixtures;
    std::vector<custody::MatchResult> real_results;

    std::uint64_t seed = 42;
    std::size_t bot_count = 12;
    std::optional<std::string> only_archetype;  // single-archetype sanity runs
    // Population rebalance: the archetype cycle the fleet is
    // built from. Empty (default) == the the prior cycle, so seasons without
    // it reproduce byte for byte. balanced_archetype_cycle() is the phase's
    // rebalanced mix; only_archetype still overrides either.
    std::vector<std::string> archetype_cycle;

    // Closed economy + cash distribution, both
    // opt-in single-variable knobs. economy default (all-zero) reproduces the
    // open economy exactly. When broker_cash_market_cap_fraction > 0, aggregate
    // broker starting cash is set to that fraction of opening market cap (Σ
    // opening_price × total_shares); when cash_lognormal_sigma > 0, each
    // broker's cash is a seeded log-normal draw around that average (bounded,
    // always positive) instead of the uniform amount.
    custody::EconomyConfig economy;
    double broker_cash_market_cap_fraction = 0.0;
    double cash_lognormal_sigma = 0.0;

    // Float sizing against aggregate deployable capital. When
    // float_capital_multiple > 0, share_divisor is recomputed so total opening
    // market cap ~= float_capital_multiple x (bot_count x starting_cash x
    // equity_allocation_fraction) -- bounding float to what the market can
    // actually absorb, so price stays sensitive to demand. 0 == leave
    // listing.share_divisor untouched.
    double float_capital_multiple = 0.0;
    double equity_allocation_fraction = 0.65;

    // Underwriter stabilization window. For the first `stabilization_window_
    // gameweeks`, the house re-posts its IPO ask each gameweek at a price
    // declining by stabilization_price_decline per gameweek (encouraging its
    // inventory to clear); at window close it retires the ask to inert treasury
    // -- withdrawn from the book and excluded from float for the rest of the
    // season, so there is no permanent supply wall. 0 == disabled: the house
    // rests its full inventory statically all season, as before.
    std::uint32_t stabilization_window_gameweeks = 0;
    double stabilization_price_decline = 0.0;
    std::uint32_t max_gameweeks = 0;            // 0 == the world's full season
    int pre_match_trading_days = 4;             // daily reassessment rounds before each lock
    int tape_lookback_rounds = 5;               // window for MarketObservation::recent_return
    std::size_t relegation_count = 3;
    std::size_t io_threads = 2;
    std::string db_path;      // "" == in-memory store
    bool verbose = false;     // per-decision reasoning log
    std::ostream* log = nullptr;  // progress + reasoning sink; null == silent

    // When set, a single always-on market maker quotes all
    // symbols alongside the bot fleet, through the SAME gateway/custody path
    // nullopt == no MM, i.e.
    // the plain bot-fleet-only behavior, so seasons without it reproduce byte
    // for byte. The A/B headline test runs one seed with and without it.
    std::optional<MarketMakerConfig> market_maker;

    // nullopt (default) == no margin system (shorting refused outright), so
    // seasons without it reproduce byte for byte. When set, the harness wires
    // a MarginEngine into the Application, computes each bot's/the MM's
    // per-symbol shorting headroom every turn, and runs a LiquidationExecutor
    // as a genuine gateway client reacting to margin breaches at
    // trading_round boundaries.
    std::optional<custody::MarginConfig> margin;

    // When set, the harness appends every season event (accounts,
    // listings, trades, results, dividends, gameweek boundaries, relegation
    // settlement) to this recording, from its already-verified observation
    // points on the one orchestrator thread -- which is what makes the
    // recording itself byte-for-byte reproducible from the seed. Non-owning;
    // null == no recording.
    exchange::observer::SeasonRecording* recording = nullptr;
    // When both are set, the harness also captures real-ledger ground truth
    // at every gameweek boundary (and after relegation settlement) for the
    // cross-check test. Non-owning; requires `recording`.
    std::vector<LedgerTruth>* ledger_truths = nullptr;
    // Live-viewing pace: sleep this long after every bot turn so a human can
    // watch the observer dashboard move. PURELY presentational -- never
    // synchronization (the lock-step protocol is unchanged); 0 == flat out.
    int pace_ms = 0;
};

struct GameweekStats {
    std::uint32_t gameweek = 0;
    std::uint64_t trades = 0;
    std::int64_t volume = 0;         // shares
    custody::Cents notional = 0;     // cents exchanged
    custody::Cents dividends = 0;    // cents credited at this gameweek's payout
    std::map<custody::Symbol, exchange::Price> closing_price;
    // Resting orders per symbol at the gameweek close (house + bots + MM), from
    // the shadow books -- the degenerate-market health metric.
    std::map<custody::Symbol, std::size_t> resting_orders;

    // Liquidity metrics, accumulated over EVERY trading round in the
    // gameweek (each round x symbol is one observation) -- the A/B evidence
    // that the MM tightens spreads and keeps books two-sided. Measured per round, NOT at the gameweek close: at
    // the close every symbol has just played, so the MM has pulled all its
    // quotes (POST_RESULT) and a close snapshot would miss its whole point.
    std::size_t two_sided_books = 0;    // (round,symbol) observations with both a bid and an ask
    std::size_t one_sided_books = 0;    // (round,symbol) observations missing a side (incl. empty)
    std::int64_t spread_ticks_sum = 0;  // Σ (best_ask - best_bid) over the two-sided observations
};

struct BotStanding {
    std::string name;
    std::string archetype;
    custody::Cents cash = 0;
    custody::Cents net_worth = 0;
};

// What one human order attempt produced (Phase 13). Unlike a bot -- whose
// unexpected reject is a shell defect that fails the season -- a human's
// invalid or unaffordable order is an expected outcome, reported back to the
// UI as a reason string and never thrown.
struct HumanOrderResult {
    bool accepted = false;
    std::string reject_reason;           // set iff !accepted
    exchange::OrderId order_id = exchange::NO_ORDER_ID;
    exchange::Qty filled = 0;            // total qty crossed immediately
    exchange::Qty rested = 0;            // remainder resting in the book
    custody::Cents notional = 0;         // exact cents exchanged across all fills
    custody::Cents avg_price = 0;        // volume-weighted fill price (0 if no fill)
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

    // closed-economy invariant:
    // Σ(all account cash) + pool.balance stays exactly equal to the total
    // initial cash allocation at every gameweek boundary. closed_economy is true
    // iff pool-funded dividends ran; cash_conserved is checked only then (the
    // open economy legitimately mints new money each gameweek).
    bool closed_economy = false;
    bool cash_conserved = true;

    // Shares each symbol's underwriter retired to inert treasury at its
    // stabilization-window close (empty when stabilization is disabled).
    std::map<custody::Symbol, custody::Shares> treasury;

    // Present iff a market maker ran. Its P&L decomposition
    // (spread capture / inventory mark / adverse selection) is part of the
    // canonical report and reconciles exactly to its leaderboard net worth.
    std::optional<MarketMakerReport> market_maker;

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

    // --- the paced driver (Phase 13) -------------------------------------
    //
    // run() decomposed into externally-driven steps so a GameweekController
    // can hold the season open between gameweeks while a human trades. ALL of
    // these must be called from ONE thread (the controller's orchestrator
    // thread) -- the lock-step protocol is single-threaded by construction.
    // run() itself is exactly start(); {open per-day rounds; resolve} per
    // gameweek; finish() -- one code path, so headless seasons reproduce
    // byte for byte.

    void start();                          // server + bots/MM/liquidator + baseline
    std::uint32_t final_gameweek() const;  // last gameweek this season will play
    std::uint32_t gameweeks_resolved() const { return gameweeks_resolved_; }
    // Opens gameweek `gw`: fresh stats + the underwriter's stabilization step,
    // then one clock advance to a day before kickoff (the paced window trades
    // at a fixed sim time; only resolve moves the clock again).
    void open_window(std::uint32_t gw);
    // One full lock-step bot/MM round inside an open window.
    void window_round(std::uint32_t gw);
    // The whole resolve batch: lock/record-date snapshot, results + reaction
    // round, pool payout + oracle verification, liquidations, boundary event.
    void resolve_gameweek(std::uint32_t gw);
    SeasonReport finish();                 // freeze, settle relegation, report

    // --- human participants (Phase 13) -----------------------------------
    //
    // A human is one more lock-step participant: a real authenticated gateway
    // session whose every order is previewed, exact-count read, and verified
    // like a bot's or the MM's. Account creation is the in-process explicit-
    // amount signup (the wire protocol cannot express an amount, so no client
    // can mint cash); trading then flows through the ordinary gateway path.
    std::size_t human_join(const std::string& name, custody::Cents starting_cash);
    HumanOrderResult human_submit(std::size_t human_index, const OrderIntent& intent);
    bool human_cancel(std::size_t human_index, exchange::OrderId order_id);

    // Read-only views for the controller/UI (orchestrator thread only).
    custody::AccountId human_account(std::size_t human_index) const;
    custody::Cents human_cash(std::size_t human_index) const;
    const std::map<custody::Symbol, custody::Shares>& human_positions(std::size_t human_index) const;
    const std::map<exchange::OrderId, OpenOrder>& human_open_orders(std::size_t human_index) const;
    // Weighted-average entry price (cents/share) per symbol the human holds a
    // position in -- the "bought for" figure for the UI's P&L.
    std::map<custody::Symbol, custody::Cents> human_avg_costs(std::size_t human_index) const;
    // Best bid / best ask per symbol from the shadow books: the price a holding
    // could be sold (bid) or a short bought back (ask) at right now, and the
    // source for the order form's price autofill. 0 == that side is empty.
    struct TopOfBook {
        exchange::Price bid = 0;
        exchange::Price ask = 0;
    };
    std::map<custody::Symbol, TopOfBook> top_of_book() const;
    // Dividends credited to each human at the most recent resolve.
    const std::map<custody::AccountId, custody::Cents>& last_human_dividends() const {
        return last_human_dividends_;
    }
    const std::map<custody::Symbol, exchange::Price>& last_trades() const { return last_trade_; }
    const WorldSource& world() const { return *world_; }
    server::app::Application& app() { return app_; }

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

    // The market maker as a harness participant: its own gateway
    // session and account, its tracked ledger echo, and the decision engine.
    // The engine holds the strategy/risk/P&L; this shell holds the transport
    // and the shadow-book-side bookkeeping, exactly like a Bot does.
    struct MarketMakerParticipant {
        std::unique_ptr<GatewayBotClient> client;
        std::unique_ptr<MarketMakerEngine> engine;
        custody::AccountId account_id = custody::NO_ACCOUNT;
        custody::Cents cash = 0;
        std::map<custody::Symbol, custody::Shares> positions;
        // Resting MM orders by wire id -> (symbol, side), so a bot taker that
        // hits an MM quote can be routed to the MM's own maker-fill frame.
        std::map<exchange::OrderId, std::pair<custody::Symbol, exchange::Side>> orders;
    };

    // Reads the shadow books for LiquidationExecutor's decision
    // core -- the harness's own mirror IS the "current best ask" the executor
    // needs, exactly as mm_observations() already reads it for the MM.
    class ShadowBookAskOracle : public custody::BestAskOracle {
    public:
        explicit ShadowBookAskOracle(const std::map<custody::Symbol, ShadowBook>& books) : books_(books) {}
        std::optional<exchange::Price> best_ask(const custody::Symbol& symbol) const override {
            auto it = books_.find(symbol);
            if (it == books_.end()) return std::nullopt;
            const exchange::Price ask = it->second.best_ask();
            return ask > 0 ? std::optional<exchange::Price>(ask) : std::nullopt;
        }

    private:
        const std::map<custody::Symbol, ShadowBook>& books_;
    };

    // A human player as a harness participant (Phase 13): the same shape as a
    // Bot minus the decision machinery -- decisions arrive from the outside
    // (the GameweekController's command queue) instead of a policy.
    // Weighted-average entry bookkeeping for one symbol's net position, so the
    // UI can show cost basis / percentage P&L. Sign follows the position (long
    // qty>0, short qty<0); basis is the total cost of |qty| shares in cents.
    // Reporting only -- never touches the engine's integer money.
    struct Lot {
        custody::Shares qty = 0;
        custody::Cents basis = 0;
    };

    struct HumanParticipant {
        std::string name;
        std::unique_ptr<GatewayBotClient> client;
        custody::AccountId account_id = custody::NO_ACCOUNT;
        custody::Cents cash = 0;
        std::map<custody::Symbol, custody::Shares> positions;
        std::map<exchange::OrderId, OpenOrder> open_orders;  // ordered => deterministic views
        std::map<custody::Symbol, Lot> lots;                 // cost basis per symbol
    };

    // Fold one human fill into its cost-basis lot (same-direction => weighted
    // average; opposite => proportional reduce, resetting basis on a flip
    // through zero).
    void note_human_fill(HumanParticipant& human, const custody::Symbol& symbol, exchange::Side side,
                         exchange::Price price, exchange::Qty qty);

    // The forced-liquidation executor as a harness participant: its own
    // gateway session, authenticated as LIQUIDATOR_ACCOUNT
    // (never via signup -- it isn't a broker), plus the transport-agnostic
    // decision core from custody. Constructed iff config_.margin is set.
    struct LiquidationParticipant {
        std::unique_ptr<GatewayBotClient> client;
        std::unique_ptr<custody::LiquidationExecutor> executor;
    };

    // --- setup ---
    void connect_and_sign_up_bots(unsigned short port);
    void connect_and_sign_up_mm(unsigned short port);  // no-op when disabled
    void seed_market_maker();                            // opening IPO purchases
    void connect_and_authenticate_liquidator(unsigned short port);  // no-op when disabled

    // --- the lock-step turn protocol ---
    void trading_round(std::uint32_t gameweek, bool reacting_to_results);
    std::vector<custody::Symbol> take_turn(std::size_t bot_index, const TickContext& ctx);
    void execute_cancels(Bot& bot, const std::vector<exchange::OrderId>& cancels);
    void execute_order(std::size_t bot_index, const OrderIntent& intent);

    // --- the market maker's interleaved turns ---
    void mm_turn(const std::vector<custody::Symbol>& symbols);  // reconcile a symbol set
    std::vector<QuoteObservation> mm_observations(const std::vector<custody::Symbol>& symbols) const;
    void mm_execute_decision(const MarketMakerDecision& decision);
    void mm_execute_cancels(const std::vector<exchange::OrderId>& cancels);
    void mm_execute_order(const OrderIntent& intent);
    // Drain the MM's own maker-side frames when a bot taker crosses its quote.
    void read_mm_maker_fill(exchange::OrderId maker_id, exchange::OrderId taker_id, exchange::Price price,
                            exchange::Qty qty, bool maker_exhausted);
    void mm_sync_portfolio();
    void apply_mm_portfolio_frame(const nlohmann::json& frame);
    // Clamp an intent to the shell's discipline (cash cover for buys, shadow
    // availability for sells, engine bounds). Returns qty 0 when not viable.
    OrderIntent clamp_intent(const Bot& bot, const OrderIntent& intent) const;
    void sync_portfolio(Bot& bot);  // get_portfolio round trip (the fence)
    void apply_portfolio_frame(Bot& bot, const nlohmann::json& frame);
    void read_maker_fill(std::size_t maker_index, exchange::OrderId maker_order_id,
                         exchange::OrderId taker_order_id, exchange::Price price, exchange::Qty qty);
    // Drain a human's own maker-side frames when another participant crosses
    // their resting order (the human analogue of read_mm_maker_fill).
    void read_human_maker_fill(std::size_t human_index, exchange::OrderId maker_order_id,
                               exchange::OrderId taker_order_id, exchange::Price price,
                               exchange::Qty qty);
    void human_sync_portfolio(HumanParticipant& human);
    void apply_human_portfolio_frame(HumanParticipant& human, const nlohmann::json& frame);
    void reduce_human_open_order(std::size_t human_index, exchange::OrderId id, exchange::Qty qty);
    AccountView build_human_view(const HumanParticipant& human) const;
    // taker_account identifies the aggressor's account (a bot's or the MM's);
    // maker_owner is the shadow owner tag (bot index, house, or MM).
    void record_trade(const custody::Symbol& symbol, exchange::Price price, exchange::Qty qty,
                      custody::AccountId taker_account, int maker_owner, exchange::Side taker_side);
    void reduce_open_order(Bot& bot, exchange::OrderId id, exchange::Qty qty);

    // --- forced liquidation ---
    // Called at trading_round boundaries: drains pending_liquidations_,
    // submitting incremental buy-to-cover orders on each breached account's
    // behalf until it is no longer breached or its book is too thin to act on
    // right now (left pending for the next round's retry either way -- see
    // the .cpp for why the margin engine's breach latch makes this the
    // harness's job, not something a re-fired handler call can drive).
    void process_liquidations();
    void liquidation_execute_order(custody::AccountId account, const custody::LiquidationOrder& plan);
    // Refresh the harness's own tracked view (bot.cash/positions or
    // mm_->cash/positions) of whichever account a liquidation fill just
    // attributed to -- the fill frame itself lands on the LIQUIDATOR's own
    // socket (it owns the order at the router level), never the target's, so
    // this is an explicit get_portfolio round trip on the target's own idle
    // session, not a push the target receives automatically.
    void sync_target_portfolio(custody::AccountId account);

    // --- recording hooks (all on the orchestrator thread) ---
    void record_initial_events();  // house account + every club's listing
    custody::AccountId account_of_owner(int shadow_owner) const;
    void capture_ledger_truth(std::uint32_t gameweek, bool after_relegation);

    // --- per-bot views ---
    std::vector<MarketObservation> build_observations(const Bot& bot, std::uint32_t gameweek) const;
    AccountView build_account_view(const Bot& bot) const;

    // --- the underwriter's stabilization window ---
    // Called at the top of each gameweek: within the window, reprice the
    // house's ask down its declining schedule (real engine + shadow book); at
    // window close, retire it to inert treasury and record the conversion. A
    // no-op when stabilization is disabled. Runs at a lock-step-quiet boundary
    // (no bot orders in flight), so the reprice/cancel enqueues strictly before
    // the round's first bot order reaches the actor.
    void underwriter_step(std::uint32_t gameweek);

    // --- season phases ---
    std::int64_t kickoff_of(std::uint32_t gameweek) const;
    void deliver_results(std::uint32_t gameweek);
    void settle_gameweek_dividends(
        std::uint32_t gameweek, GameweekStats& stats,
        const std::vector<std::map<custody::Symbol, custody::Shares>>& record_positions,
        const std::vector<std::map<custody::Symbol, custody::Shares>>& human_record_positions,
        custody::Cents pool_before);
    // Shared top-of-gameweek setup (stats + underwriter step) -- open_window
    // minus the paced clock advance, so run() keeps its exact statement order.
    void begin_gameweek(std::uint32_t gw);
    SeasonReport finalize(std::uint32_t gameweeks_played, std::vector<GameweekStats> per_gameweek);
    void shutdown();  // idempotent: close clients, stop the app, join the server

    void log_line(const std::string& line);

    SeasonConfig config_;
    // Builds the synthetic Elo world or a real-season replay from config
    // (see SeasonConfig::real_fixtures). Static so it can run in the ctor init
    // list before app_, which takes the resulting provider by reference.
    static std::unique_ptr<WorldSource> make_world(const SeasonConfig& config, std::uint64_t seed,
                                                   std::function<std::int64_t()> now);

    SeedTree seeds_;
    SimulatedClock clock_;
    std::unique_ptr<WorldSource> world_;  // synthetic or real; never null after construction
    server::app::Application app_;
    std::thread server_thread_;
    boost::asio::io_context client_io_;

    std::vector<Bot> bots_;
    std::vector<HumanParticipant> humans_;  // empty in headless runs
    // Every live human wire order id -> owning human index, for the same
    // "learned house id must not be a tracked order" collision checks that
    // order_records_ and mm_->orders serve.
    std::map<exchange::OrderId, std::size_t> human_order_index_;
    std::map<custody::AccountId, custody::Cents> last_human_dividends_;
    std::unique_ptr<MarketMakerParticipant> mm_;  // null == no market maker
    std::unique_ptr<LiquidationParticipant> liquidation_;  // null == no margin system
    // Accounts MarginEngine's breach handler has flagged, not yet resolved.
    // std::set (ordered), not unordered_set: process_liquidations() iterates
    // this to decide submission order -- a decision path -- and once an
    // account breaches, MarginEngine's own latch means IT won't re-fire while
    // still breached, so the harness (not the handler) is what keeps retrying
    // until state().breached is actually false.
    std::set<custody::AccountId> pending_liquidations_;
    // Dedupe for Insolvency events: mark_insolvent/is_insolvent is a latch
    // that never resets, so without this an account stuck at the floor would
    // append a fresh Insolvency event every round it's re-checked.
    std::set<custody::AccountId> recorded_insolvent_;
    std::map<custody::Symbol, ShadowBook> books_;
    // Declared after books_ so this reference binds to an already-constructed
    // object (avoids -Wreorder, treated as an error by this build).
    ShadowBookAskOracle liquidation_asks_{books_};
    std::map<custody::Symbol, exchange::Price> last_trade_;
    // The house's current resting ask price per symbol while the stabilization
    // window is open; the entry is erased when the ask is retired to treasury,
    // so its absence marks a symbol whose underwriter has exited.
    std::map<custody::Symbol, exchange::Price> house_ask_price_;
    // Shares retired to inert treasury at each symbol's window close (unsold
    // underwriter inventory, withdrawn from the book and excluded from float).
    std::map<custody::Symbol, custody::Shares> treasury_;
    std::map<custody::Symbol, std::deque<exchange::Price>> tape_history_;
    std::unordered_map<exchange::OrderId, OrderRecord> order_records_;
    // Next fixture per club (kickoff, opponent, home?), maintained per round
    // from the world's public fixture list.
    std::vector<custody::Fixture> fixtures_;

    std::int64_t tick_counter_ = 0;
    // Paced-driver bookkeeping: the gameweek currently open/resolving owns
    // window_stats_ (run() shares it so both drivers are one code path), and
    // per_gameweek_ accumulates resolved gameweeks for the final report.
    GameweekStats window_stats_;
    std::vector<GameweekStats> per_gameweek_;
    std::uint32_t gameweeks_resolved_ = 0;
    bool started_ = false;
    // The closed-economy baseline captured once after all signups: Σ(all account
    // cash) + pool at that instant. Every gameweek boundary must still equal it
    // when pool-funded dividends run (fees/dividends only MOVE cash). Latched
    // false on any divergence.
    custody::Cents initial_system_cash_ = 0;
    bool cash_conserved_ = true;
    GameweekStats* current_stats_ = nullptr;  // where record_trade accumulates
    std::uint32_t current_gameweek_ = 0;      // stamped onto recorded trade events
    // The market maker's record-date holdings, snapshotted at the gameweek lock
    // for the independent dividend oracle (mirrors the per-bot record_positions).
    std::map<custody::Symbol, custody::Shares> mm_record_positions_;
    // Per-gameweek-boundary samples for the MM directional-exposure metric: the
    // mark-to-market value of its inventory (Σ position × price -- the pure
    // directional signal, excluding cash/spread/dividends), and a market index
    // (mean club price relative to opening). Their period-over-period changes
    // are correlated in finalize(): a neutral MM holds ~0 inventory, so its
    // holdings value barely moves and the correlation stays near zero.
    std::vector<custody::Cents> mm_holdings_samples_;
    std::vector<double> market_index_samples_;
};

}  // namespace exchange::sim
