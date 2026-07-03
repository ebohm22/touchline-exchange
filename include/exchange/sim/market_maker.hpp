#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/sim/strategy_policy.hpp"
#include "exchange/types.hpp"

// The market maker -- one always-on liquidity provider
// quoting a bid and an ask on every listed symbol, earning the spread,
// managing inventory risk, and defending itself around match-result
// information shocks.
//
// Everything here is the DECISION core: pure computation over public market
// data (tape prints, top-of-book aggregates, the fixture calendar) plus the
// MM's own account state -- no Asio, no Boost, no ground truth. The transport shell lives in the season
// harness, which drives this engine in lock-step exactly as it drives the
// bot fleet -- the MM is an ordinary gateway client.
//
// Design tenets carried from the plan:
//   - Risk limits are constitutive, not decorative (3.4): the kill switch and
//     position/exposure caps are checked before any quote is produced, and a
//     halted engine stays halted until explicitly restarted.
//   - Every strategy parameter lives in MarketMakerConfig (3.5) -- retuning is
//     a value change, never a rebuild; naive_windows() derives the deliberate
//     always-tight baseline for the adverse-selection comparison (2.7).
//   - QuotingPolicy is a pure function of its inputs (4.2), so 2.7's exact
//     input/output tests need no scaffolding.
namespace exchange::sim {

// --- configuration -----------

struct MarketMakerConfig {
    // Fair value: EWMA of tape prints, blended per query with the visible
    // non-own book midpoint. Fast to update, never consulted stale (1.2).
    double ewma_alpha = 0.35;      // weight of each new print
    double midpoint_blend = 0.25;  // weight of the guarded midpoint at query time

    // Quoting (2.2).
    exchange::Price base_half_spread = 12;  // ticks (== cents)
    exchange::Qty base_size = 6;            // shares per side, NORMAL window
    double skew_ticks_per_share = 0.75;     // quote shift per share of inventory deviation
    // OrderManager churn control (1.2 queue position): keep a live quote when
    // its price is within tolerance of the fresh target and it retains at
    // least refresh_remaining_fraction of its intended size.
    exchange::Price requote_tolerance_ticks = 2;
    double refresh_remaining_fraction = 0.5;

    // Match-window state machine (2.3) -- the defining strategy element.
    std::int64_t pre_match_window_s = 30 * 3600;  // PRE_MATCH from kickoff - this
    double pre_match_spread_mult = 2.5;
    double pre_match_size_mult = 0.5;
    bool pull_in_match = true;          // pull quotes entirely while a match is unresolved
    double in_match_spread_mult = 4.0;  // used only when not pulled
    bool pull_post_result = true;       // stay out until fair value re-converges
    double post_result_spread_mult = 3.0;
    // POST_RESULT ends when either bound is reached: the EWMA has absorbed
    // this many post-result prints on the symbol, or this many decision
    // rounds have passed since the result.
    int post_result_min_trades = 3;
    int post_result_settle_rounds = 2;

    // Inventory. Two modes:
    //   inventory_neutral == false: the legacy model -- seeded like the house
    //     (an opening buy from each club's IPO ask), then a target that glides
    //     linearly to zero by season end as the inventory distributes out.
    //   inventory_neutral == true: target_position is zero for every symbol at
    //     all times, with no opening seed. The MM holds no structural long; it
    //     supports its ask quotes with shorting (bounded by margin) rather than
    //     inventory ownership. This removes the directional exposure -- being
    //     forced long and marking losses when a club falls -- that otherwise
    //     dominates its P&L. Requires the margin system (shorting) to be on.
    bool inventory_neutral = false;
    exchange::Qty seed_qty = 24;      // per-symbol opening purchase (cash-bounded, seed mode only)
    double seed_cash_fraction = 0.6;  // never spend more than this seeding

    // Fee-clearance sanity margin: round-trip spread capture must exceed the
    // round-trip transaction fee by at least this factor, or the MM loses on
    // every round trip regardless of how well its quotes are timed. Checked via
    // clears_fee() before trusting a full-season P&L.
    double fee_safety_margin = 1.5;

    // Risk (2.5) -- built and tested before strategy tuning (3.4).
    custody::Shares max_position = 60;   // per symbol
    double unwind_trigger_fraction = 0.8;  // beyond this x max_position: take liquidity
    double unwind_release_fraction = 0.6;  // unwind back to this x max_position
    exchange::Price unwind_cross_ticks = 8;  // how far through the touch an unwind may price
    custody::Cents max_gross_exposure = 900'000;  // cap on sum(position x last), cents
    custody::Cents loss_limit = 150'000;  // kill switch: session P&L <= -this halts everything

    // The MM's edge on a full round trip is 2 x base_half_spread ticks; the
    // cost is the transaction fee on both the buy and the sell. Returns true iff
    // the edge clears the cost by fee_safety_margin at the given reference price.
    // A false here means no strategy tuning can make the MM profitable -- only a
    // wider spread (or a lower fee) can -- so it is checked before any full
    // season is used to judge other tuning.
    bool clears_fee(std::int64_t transaction_fee_bps, exchange::Price reference_price) const {
        const double round_trip_capture = 2.0 * static_cast<double>(base_half_spread);
        const double round_trip_fee =
            2.0 * (static_cast<double>(transaction_fee_bps) / 10'000.0) * static_cast<double>(reference_price);
        return round_trip_capture > round_trip_fee * fee_safety_margin;
    }

    // The always-tight baseline: window RESPONSES off (no widening, no pulling),
    // measurement and everything else untouched.
    MarketMakerConfig naive_windows() const {
        MarketMakerConfig naive = *this;
        naive.pre_match_spread_mult = 1.0;
        naive.pre_match_size_mult = 1.0;
        naive.pull_in_match = false;
        naive.in_match_spread_mult = 1.0;
        naive.pull_post_result = false;
        naive.post_result_spread_mult = 1.0;
        return naive;
    }
};

// Committed-JSON loader (config/market_maker.json), same fail-fast policy as
// the custody loaders: throws std::runtime_error on a missing file or
// malformed content; absent keys keep their defaults.
MarketMakerConfig load_market_maker_config(const std::string& path);

// --- the match-window state machine -------------------------------

enum class QuoteWindowState { Normal, PreMatch, InMatch, PostResult };

std::string_view window_name(QuoteWindowState state);

// The MM's own view of the public fixture calendar: every information shock
// is scheduled, so the engine always knows when it is about to be (or still
// is) at an informational disadvantage. Results are marked as the shell
// relays the public announcements; kickoff order per symbol is the arrival
// order of that symbol's results (one fixture per club per gameweek).
class FixtureCalendar {
public:
    explicit FixtureCalendar(const std::vector<custody::Fixture>& fixtures);

    void on_result(const custody::Symbol& home, const custody::Symbol& away);

    // A match involving `symbol` has kicked off and its result has not been
    // announced yet -- the maximally-exposed stretch (2.3).
    bool in_match(const custody::Symbol& symbol, std::int64_t now) const;
    // Seconds to the next unresolved kickoff (negative while it is underway);
    // INT64_MAX when the symbol has none left -- "infinitely far away" keeps
    // every window comparison correct without a sentinel branch.
    std::int64_t seconds_to_kickoff(const custody::Symbol& symbol, std::int64_t now) const;

private:
    std::map<custody::Symbol, std::vector<std::int64_t>> kickoffs_;  // ascending
    std::map<custody::Symbol, std::size_t> next_unresolved_;
};

// --- public-picture value types ------------------------------------------------

// One symbol's public picture at decision time, assembled by the shell from
// exactly what the public market-data feed publishes: the tape and the aggregated touch.
struct QuoteObservation {
    custody::Symbol symbol;
    exchange::Price last_trade = 0;
    exchange::Price best_bid = 0;  // 0 == side empty; aggregate includes own quotes
    exchange::Price best_ask = 0;
    exchange::Qty best_bid_qty = 0;
    exchange::Qty best_ask_qty = 0;
};

// A live resting quote as the OrderManager tracks it.
struct LiveQuote {
    exchange::OrderId id = 0;
    exchange::Price price = 0;
    exchange::Qty placed = 0;
    exchange::Qty remaining = 0;
    bool unwind = false;  // a taker unwind's rested remainder, never a normal quote
};

// The best touch that is visibly NOT the MM's own quote: 0 when the side is
// empty or (as far as an aggregate feed lets it tell) is only its own order.
exchange::Price other_best_bid(const QuoteObservation& obs, const std::optional<LiveQuote>& own_bid);
exchange::Price other_best_ask(const QuoteObservation& obs, const std::optional<LiveQuote>& own_ask);

// --- fair value ---------------------------------------------

// EWMA of tape prints, blended at query time with the book midpoint where
// both touches are visibly not the MM's own quotes. The self-reference guard
// matters: the public feed aggregates the MM's own orders into the touch, and
// a fair value fed by its own quotes would drift on its own echo.
class FairValueModel {
public:
    FairValueModel(double ewma_alpha, double midpoint_blend)
        : alpha_(ewma_alpha), blend_(midpoint_blend) {}

    void on_trade(const custody::Symbol& symbol, exchange::Price price);

    // own_bid/own_ask: the MM's live quotes (nullopt when none). Returns
    // integer ticks, >= 1. Seeds the EWMA from last_trade on first sight of a
    // symbol.
    exchange::Price fair(const QuoteObservation& obs, const std::optional<LiveQuote>& own_bid,
                         const std::optional<LiveQuote>& own_ask);

private:
    double alpha_;
    double blend_;
    std::map<custody::Symbol, double> ewma_;
};

// --- quoting policy ---------------------

struct Quote {
    exchange::Price price = 0;
    exchange::Qty size = 0;

    friend bool operator==(const Quote&, const Quote&) = default;
};

struct DesiredQuotes {
    std::optional<Quote> bid;
    std::optional<Quote> ask;

    friend bool operator==(const DesiredQuotes&, const DesiredQuotes&) = default;
};

// The plan's formula, exactly:
//   half   = base_half_spread x width_mult(window)   (>= 1 tick)
//   skew   = skew_ticks_per_share x (position - target)
//   bid    = fair - half - skew,  ask = fair + half - skew
//   sizes  = base_size x size_mult(window), capped by risk headroom
// plus the maker discipline (1.2): a NORMAL quote never crosses visible
// non-own liquidity (bid <= other_ask - 1, ask >= other_bid + 1). Sides are
// dropped (nullopt) when the window pulls quotes, a cap zeroes the size, or
// a price would leave [1, MAX_PRICE].
//   spendable      -- cash available for the new bid's notional
//   sellable       -- shares available for the new ask: held position plus
//                     any margin-bounded shorting headroom the
//                     caller has already added in -- this function itself
//                     stays agnostic to where the ceiling comes from, it just
//                     never asks for more than it's given
//   gross_headroom -- room left under max_gross_exposure, cents
DesiredQuotes desired_quotes(const MarketMakerConfig& config, exchange::Price fair,
                             custody::Shares position, custody::Shares target,
                             QuoteWindowState window, custody::Cents spendable,
                             custody::Shares sellable, custody::Cents gross_headroom,
                             exchange::Price visible_other_bid, exchange::Price visible_other_ask);

// --- the order manager --------------------------

// Tracks the MM's live resting orders (at most one per side per symbol) and
// diffs desired against actual into the MINIMAL cancel/replace set: a quote
// whose price is within requote_tolerance_ticks of the fresh target and whose
// remaining size is still >= refresh_remaining_fraction of the new desired
// size is left alone -- cancelling it would forfeit queue position (1.2).
//
// State reconvergence: fills observed against tracked orders arrive via
// on_fill (possibly between reconcile passes -- other participants trade with
// the MM's quotes while it isn't looking); a fully consumed order leaves its
// slot empty, so the next reconcile re-places it. Cancels emitted by
// reconcile are removed from tracking immediately: in the lock-step protocol
// they are guaranteed to execute before anything else the engine does, so
// there is no cancel-in-flight limbo to model.
class OrderManager {
public:
    struct Actions {
        std::vector<exchange::OrderId> cancels;
        std::vector<Quote> place_bid;  // 0 or 1 entries; concrete order ids arrive via on_placed
        std::vector<Quote> place_ask;
    };

    Actions reconcile(const custody::Symbol& symbol, const DesiredQuotes& desired,
                      const MarketMakerConfig& config);

    // Cancel everything everywhere (the kill switch's arm). Also used per
    // symbol by the unwind path via reconcile with an empty DesiredQuotes.
    std::vector<exchange::OrderId> cancel_all();

    void on_placed(const custody::Symbol& symbol, exchange::Side side, exchange::OrderId id,
                   exchange::Price price, exchange::Qty placed, exchange::Qty rested, bool unwind);
    // A fill against a tracked order (maker side). Unknown ids throw -- the
    // shell only reports fills the shadow book already attributed to the MM.
    void on_fill(exchange::OrderId id, exchange::Qty qty);

    const std::optional<LiveQuote>& bid(const custody::Symbol& symbol) const;
    const std::optional<LiveQuote>& ask(const custody::Symbol& symbol) const;
    // Total committed notional of live bids (price x remaining) -- the open
    // buy exposure a solvent client must budget against (mirrors the shell).
    custody::Cents open_bid_notional() const;
    std::size_t live_order_count() const;

private:
    struct Slots {
        std::optional<LiveQuote> bid;
        std::optional<LiveQuote> ask;
    };
    std::map<custody::Symbol, Slots> slots_;  // ordered: deterministic iteration
};

// --- P&L accounting ------------------------------------------------

// Decomposed P&L, FIFO-lot exact (integer cents throughout):
//   realized  -- completed round trips: sell proceeds minus FIFO cost of the
//                shares sold. Spread capture lands here.
//   mtm       -- unrealized: sum over open lots of (mark - lot price) x qty.
//   dividends -- gameweek payouts on inventory held through locks.
//   adverse   -- the OVERLAY estimate (not additive with the above): fills
//                marked as at-risk (near/inside a match window) scored
//                against the re-converged price once the result settles.
//                Negative == the MM was on the wrong side of informed flow.
class PnlLedger {
public:
    void on_fill(const custody::Symbol& symbol, exchange::Side side, exchange::Price price,
                 exchange::Qty qty, bool adverse_marked);
    void on_dividend(custody::Cents amount);
    // The per-side transaction fee the real ledger charged on one of
    // the MM's own fills. Folded into BOTH cash_flow_ (so expected_cash() keeps
    // matching the real ledger) and realized_ (so session_pnl still reconciles
    // to net worth minus starting cash exactly) -- a fee is a genuine realized
    // cost, same category as round-trip spread P&L. A no-op when amount is 0
    // (the economy off), so economy-off seasons are unaffected.
    void on_fee(custody::Cents amount);
    // Score and clear this symbol's marked fills against the settled price.
    void settle_adverse(const custody::Symbol& symbol, exchange::Price reference);

    custody::Cents realized() const { return realized_; }
    custody::Cents dividends() const { return dividends_; }
    custody::Cents fees() const { return fees_; }  // total transaction fees paid (a positive drag)
    custody::Cents cash_flow() const { return cash_flow_; }  // sells - buys, cents
    custody::Cents mark_to_market(const std::map<custody::Symbol, exchange::Price>& marks) const;
    // adverse so far + what the outstanding marks would score at `marks` --
    // report-time view that leaves the running state untouched.
    custody::Cents adverse_selection(const std::map<custody::Symbol, exchange::Price>& marks) const;
    custody::Shares position(const custody::Symbol& symbol) const;

private:
    struct Lot {
        exchange::Price price;
        custody::Shares qty;
    };
    struct AdverseMark {
        exchange::Side side;
        exchange::Price price;
        exchange::Qty qty;
    };
    std::map<custody::Symbol, std::deque<Lot>> lots_;
    std::map<custody::Symbol, std::vector<AdverseMark>> marks_;
    custody::Cents realized_ = 0;
    custody::Cents dividends_ = 0;
    custody::Cents adverse_ = 0;
    custody::Cents cash_flow_ = 0;
    custody::Cents fees_ = 0;
};

// --- risk manager ---------------------------------------------------

// Per-symbol position caps and the global gross-exposure cap feed the sizing
// math; the loss-limit kill switch latches: once fired, the engine cancels
// everything and refuses to quote until restart() -- the explicit, deliberate
// act the plan requires (never an automatic resume).
class RiskManager {
public:
    explicit RiskManager(const MarketMakerConfig& config) : config_(config) {}

    bool halted() const { return halted_; }
    // True exactly once, at the crossing.
    bool check_kill_switch(custody::Cents session_pnl);
    void restart() { halted_ = false; }

    custody::Shares unwind_trigger() const;
    custody::Shares unwind_release_target() const;
    custody::Cents gross_exposure(const std::map<custody::Symbol, custody::Shares>& positions,
                                  const std::map<custody::Symbol, exchange::Price>& marks) const;

    // How many MORE shares of `symbol` the MM could sell (going
    // further short) right now without breaching initial margin -- the same
    // formula custody::max_additional_short uses, applied to the MM's own
    // echoed state (positions/marks/cash) rather than a live CustodyLedger,
    // since the decision core takes plain data, never a live ledger
    // reference (that stays the shell's job, same as every bot). The MM is
    // subject to the identical maintenance requirements as any account --
    // no exemption: its own shorts feed the same margin arithmetic.
    custody::Shares max_additional_short(const custody::Symbol& symbol, custody::Cents cash,
                                         const std::map<custody::Symbol, custody::Shares>& positions,
                                         const std::map<custody::Symbol, exchange::Price>& marks,
                                         const custody::MarginConfig& margin_cfg) const;

private:
    MarketMakerConfig config_;
    bool halted_ = false;
};

// --- the engine -----------------

struct MarketMakerReport {
    custody::Cents realized_spread = 0;  // spread capture NET of fees (fees already deducted)
    custody::Cents inventory_mtm = 0;
    custody::Cents dividends = 0;
    custody::Cents adverse_selection = 0;
    // Total transaction fees paid over the season (the explicit fee-drag line):
    // realized_spread already has this subtracted, so gross spread capture is
    // realized_spread + fees_paid. A positive realized_spread means the MM's
    // edge cleared the fee.
    custody::Cents fees_paid = 0;
    // Correlation between the MM's per-gameweek P&L and the market's per-gameweek
    // return: ~0 for a neutral liquidity provider, strongly positive for an
    // accidental long-only fund. Filled by the harness.
    double directional_exposure = 0.0;
    custody::Cents session_pnl = 0;  // realized + mtm + dividends
    bool kill_switch_fired = false;
    std::uint64_t unwinds = 0;
    std::uint64_t quotes_placed = 0;
    std::uint64_t quotes_cancelled = 0;
    std::int64_t maker_volume = 0;  // shares
    std::int64_t taker_volume = 0;  // shares (seeding + unwinds)
    // Filled in by the season harness from the production leaderboard.
    custody::Cents final_cash = 0;
    custody::Cents final_net_worth = 0;

    std::string canonical() const;  // one deterministic block for SeasonReport::canonical
};

struct MarketMakerDecision {
    std::vector<exchange::OrderId> cancels;
    std::vector<OrderIntent> orders;
    std::vector<std::string> log;  // decision log lines; critical events always
};

class MarketMakerEngine {
public:
    MarketMakerEngine(MarketMakerConfig config, const std::vector<custody::Fixture>& fixtures,
                      std::uint32_t total_gameweeks, bool verbose);

    // --- shell feeds (lock-step, all on the orchestrator thread) ---
    void begin_round(std::uint32_t gameweek);
    void on_trade(const custody::Symbol& symbol, exchange::Price price);  // every public print
    void on_result(const custody::Symbol& home, const custody::Symbol& away);
    void on_own_fill(const custody::Symbol& symbol, exchange::Side side, exchange::Price price,
                     exchange::Qty qty, exchange::OrderId order_id, bool taker, std::int64_t now);
    void on_order_placed(const custody::Symbol& symbol, exchange::Side side, exchange::OrderId id,
                         exchange::Price price, exchange::Qty placed, exchange::Qty rested);
    void on_dividend(custody::Cents amount);
    // Forwards to PnlLedger::on_fee -- see its doc comment. Called by
    // the harness whenever one of the MM's own fills incurred the transaction
    // fee, so the engine's independent cash/P&L tracking stays exact against
    // the real ledger.
    void on_fee(custody::Cents amount);

    // --- decisions ---
    // Season start (3.1): buy up to seed_qty of every symbol from the visible
    // IPO ask, bounded by seed_cash_fraction of cash; records the per-symbol
    // inventory targets the season glides down from. Call once, before round 1.
    MarketMakerDecision initial_inventory(const std::vector<QuoteObservation>& observations,
                                          custody::Cents cash);
    // One reconcile pass over `observations` (the shell chooses the full set
    // -- the heartbeat -- or just the symbols the last turn touched).
    // `positions` and `cash` are the ledger echo; the engine cross-checks its
    // own FIFO book against them and throws on any divergence. margin_cfg is
    // nullable: null reproduces plain no-short behavior
    // exactly (asks never size beyond held inventory); when set, asks may
    // size beyond it up to RiskManager::max_additional_short's headroom, and
    // target_position (glide_target) may reach/cross zero.
    MarketMakerDecision decide(std::int64_t now, const std::vector<QuoteObservation>& observations,
                               const std::map<custody::Symbol, custody::Shares>& positions,
                               custody::Cents cash, const custody::MarginConfig* margin_cfg = nullptr);

    // --- state / verification / report ---
    bool halted() const { return risk_.halted(); }
    QuoteWindowState window_state(const custody::Symbol& symbol, std::int64_t now) const;
    custody::Shares target_position(const custody::Symbol& symbol) const;
    // What the ledger must say the MM's cash is right now (starting cash +
    // signed fill flow + dividends) -- the shell's cash reconciliation check.
    custody::Cents expected_cash() const;
    std::size_t live_order_count() const { return orders_.live_order_count(); }

    MarketMakerReport report(const std::map<custody::Symbol, exchange::Price>& final_marks) const;

private:
    struct Settling {
        bool active = false;
        std::uint64_t result_round = 0;
        int trades_since = 0;
    };

    bool adverse_marked(const custody::Symbol& symbol, std::int64_t now) const;
    custody::Shares glide_target(const custody::Symbol& symbol) const;
    void append_log(MarketMakerDecision& decision, std::string line, bool critical) const;

    MarketMakerConfig config_;
    FixtureCalendar calendar_;
    FairValueModel fair_value_;
    OrderManager orders_;
    PnlLedger pnl_;
    RiskManager risk_;

    std::uint32_t total_gameweeks_;
    bool verbose_;
    std::uint32_t gameweek_ = 0;
    std::uint64_t round_ = 0;
    bool seeded_ = false;
    custody::Cents starting_cash_ = 0;
    std::map<custody::Symbol, custody::Shares> seed_target_;
    std::map<custody::Symbol, Settling> settling_;
    std::map<custody::Symbol, exchange::Price> marks_;  // last print per symbol
    // Symbols whose next sell placement is an unwind's rested remainder --
    // set when decide() emits the taker order, consumed by on_order_placed.
    std::set<custody::Symbol> pending_unwind_;

    // Report counters.
    bool kill_switch_fired_ = false;
    std::uint64_t unwinds_ = 0;
    std::uint64_t quotes_placed_ = 0;
    std::uint64_t quotes_cancelled_ = 0;
    std::int64_t maker_volume_ = 0;
    std::int64_t taker_volume_ = 0;
};

}  // namespace exchange::sim
