#include "exchange/sim/market_maker.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace exchange::sim {

// ============================================================================
// configuration
// ============================================================================

namespace {

using json = nlohmann::json;

double dbl_or(const json& j, const char* key, double fallback) {
    return j.contains(key) && j[key].is_number() ? j[key].get<double>() : fallback;
}
std::int64_t i64_or(const json& j, const char* key, std::int64_t fallback) {
    return j.contains(key) && j[key].is_number() ? j[key].get<std::int64_t>() : fallback;
}
bool bool_or(const json& j, const char* key, bool fallback) {
    return j.contains(key) && j[key].is_boolean() ? j[key].get<bool>() : fallback;
}

}  // namespace

MarketMakerConfig load_market_maker_config(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("market_maker config: cannot open " + path);
    json j = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) throw std::runtime_error("market_maker config: malformed JSON in " + path);

    MarketMakerConfig c;  // any absent key keeps its default
    c.ewma_alpha = dbl_or(j, "ewma_alpha", c.ewma_alpha);
    c.midpoint_blend = dbl_or(j, "midpoint_blend", c.midpoint_blend);
    c.base_half_spread = i64_or(j, "base_half_spread", c.base_half_spread);
    c.base_size = i64_or(j, "base_size", c.base_size);
    c.skew_ticks_per_share = dbl_or(j, "skew_ticks_per_share", c.skew_ticks_per_share);
    c.requote_tolerance_ticks = i64_or(j, "requote_tolerance_ticks", c.requote_tolerance_ticks);
    c.refresh_remaining_fraction = dbl_or(j, "refresh_remaining_fraction", c.refresh_remaining_fraction);
    c.pre_match_window_s = i64_or(j, "pre_match_window_s", c.pre_match_window_s);
    c.pre_match_spread_mult = dbl_or(j, "pre_match_spread_mult", c.pre_match_spread_mult);
    c.pre_match_size_mult = dbl_or(j, "pre_match_size_mult", c.pre_match_size_mult);
    c.pull_in_match = bool_or(j, "pull_in_match", c.pull_in_match);
    c.in_match_spread_mult = dbl_or(j, "in_match_spread_mult", c.in_match_spread_mult);
    c.pull_post_result = bool_or(j, "pull_post_result", c.pull_post_result);
    c.post_result_spread_mult = dbl_or(j, "post_result_spread_mult", c.post_result_spread_mult);
    c.post_result_min_trades = static_cast<int>(i64_or(j, "post_result_min_trades", c.post_result_min_trades));
    c.post_result_settle_rounds =
        static_cast<int>(i64_or(j, "post_result_settle_rounds", c.post_result_settle_rounds));
    c.inventory_neutral = bool_or(j, "inventory_neutral", c.inventory_neutral);
    c.seed_qty = i64_or(j, "seed_qty", c.seed_qty);
    c.seed_cash_fraction = dbl_or(j, "seed_cash_fraction", c.seed_cash_fraction);
    c.fee_safety_margin = dbl_or(j, "fee_safety_margin", c.fee_safety_margin);
    c.max_position = i64_or(j, "max_position", c.max_position);
    c.unwind_trigger_fraction = dbl_or(j, "unwind_trigger_fraction", c.unwind_trigger_fraction);
    c.unwind_release_fraction = dbl_or(j, "unwind_release_fraction", c.unwind_release_fraction);
    c.unwind_cross_ticks = i64_or(j, "unwind_cross_ticks", c.unwind_cross_ticks);
    c.max_gross_exposure = i64_or(j, "max_gross_exposure", c.max_gross_exposure);
    c.loss_limit = i64_or(j, "loss_limit", c.loss_limit);
    return c;
}

// ============================================================================
// match-window state machine
// ============================================================================

std::string_view window_name(QuoteWindowState state) {
    switch (state) {
        case QuoteWindowState::Normal: return "NORMAL";
        case QuoteWindowState::PreMatch: return "PRE_MATCH";
        case QuoteWindowState::InMatch: return "IN_MATCH";
        case QuoteWindowState::PostResult: return "POST_RESULT";
    }
    return "NORMAL";
}

FixtureCalendar::FixtureCalendar(const std::vector<custody::Fixture>& fixtures) {
    for (const auto& f : fixtures) {
        kickoffs_[f.home].push_back(f.kickoff_epoch_s);
        kickoffs_[f.away].push_back(f.kickoff_epoch_s);
    }
    for (auto& [symbol, times] : kickoffs_) {
        std::sort(times.begin(), times.end());
        next_unresolved_[symbol] = 0;
    }
}

void FixtureCalendar::on_result(const custody::Symbol& home, const custody::Symbol& away) {
    for (const custody::Symbol& s : {home, away}) {
        auto it = next_unresolved_.find(s);
        if (it != next_unresolved_.end() && it->second < kickoffs_[s].size()) ++it->second;
    }
}

bool FixtureCalendar::in_match(const custody::Symbol& symbol, std::int64_t now) const {
    auto ko = kickoffs_.find(symbol);
    auto nx = next_unresolved_.find(symbol);
    if (ko == kickoffs_.end() || nx == next_unresolved_.end()) return false;
    if (nx->second >= ko->second.size()) return false;
    // The next unresolved fixture has kicked off but no result has landed.
    return ko->second[nx->second] <= now;
}

std::int64_t FixtureCalendar::seconds_to_kickoff(const custody::Symbol& symbol, std::int64_t now) const {
    auto ko = kickoffs_.find(symbol);
    auto nx = next_unresolved_.find(symbol);
    if (ko == kickoffs_.end() || nx == next_unresolved_.end()) return std::numeric_limits<std::int64_t>::max();
    if (nx->second >= ko->second.size()) return std::numeric_limits<std::int64_t>::max();
    return ko->second[nx->second] - now;
}

// ============================================================================
// fair value
// ============================================================================

exchange::Price other_best_bid(const QuoteObservation& obs, const std::optional<LiveQuote>& own_bid) {
    // The aggregate touch is the MM's own quote alone iff our bid sits AT the
    // best price and accounts for the entire aggregate qty there. Otherwise
    // some other participant is at (or better than) the touch.
    if (own_bid && own_bid->price == obs.best_bid && own_bid->remaining >= obs.best_bid_qty) return 0;
    return obs.best_bid;
}

exchange::Price other_best_ask(const QuoteObservation& obs, const std::optional<LiveQuote>& own_ask) {
    if (own_ask && own_ask->price == obs.best_ask && own_ask->remaining >= obs.best_ask_qty) return 0;
    return obs.best_ask;
}

void FairValueModel::on_trade(const custody::Symbol& symbol, exchange::Price price) {
    auto it = ewma_.find(symbol);
    if (it == ewma_.end()) {
        ewma_[symbol] = static_cast<double>(price);
    } else {
        it->second = alpha_ * static_cast<double>(price) + (1.0 - alpha_) * it->second;
    }
}

exchange::Price FairValueModel::fair(const QuoteObservation& obs, const std::optional<LiveQuote>& own_bid,
                                     const std::optional<LiveQuote>& own_ask) {
    auto it = ewma_.find(obs.symbol);
    if (it == ewma_.end()) it = ewma_.emplace(obs.symbol, static_cast<double>(obs.last_trade)).first;
    double value = it->second;

    // Blend toward the midpoint of the visible NON-OWN book, when both sides
    // are genuinely someone else's -- never toward the MM's own echo (1.2).
    const exchange::Price ob = other_best_bid(obs, own_bid);
    const exchange::Price oa = other_best_ask(obs, own_ask);
    if (ob > 0 && oa > 0) {
        const double mid = 0.5 * (static_cast<double>(ob) + static_cast<double>(oa));
        value = (1.0 - blend_) * value + blend_ * mid;
    }
    const auto rounded = static_cast<exchange::Price>(std::llround(value));
    return rounded < 1 ? 1 : rounded;
}

// ============================================================================
// quoting policy (pure)
// ============================================================================

namespace {

struct WindowMult {
    double spread = 1.0;
    double size = 1.0;
    bool quote = true;
};

WindowMult window_mult(const MarketMakerConfig& c, QuoteWindowState state) {
    switch (state) {
        case QuoteWindowState::Normal:
            return {1.0, 1.0, true};
        case QuoteWindowState::PreMatch:
            return {c.pre_match_spread_mult, c.pre_match_size_mult, true};
        case QuoteWindowState::InMatch:
            return c.pull_in_match ? WindowMult{0.0, 0.0, false}
                                   : WindowMult{c.in_match_spread_mult, c.pre_match_size_mult, true};
        case QuoteWindowState::PostResult:
            return c.pull_post_result ? WindowMult{0.0, 0.0, false}
                                      : WindowMult{c.post_result_spread_mult, c.pre_match_size_mult, true};
    }
    return {1.0, 1.0, true};
}

}  // namespace

DesiredQuotes desired_quotes(const MarketMakerConfig& config, exchange::Price fair,
                             custody::Shares position, custody::Shares target, QuoteWindowState window,
                             custody::Cents spendable, custody::Shares sellable,
                             custody::Cents gross_headroom, exchange::Price visible_other_bid,
                             exchange::Price visible_other_ask) {
    DesiredQuotes dq;
    const WindowMult m = window_mult(config, window);
    if (!m.quote) return dq;  // window pulls quotes entirely (2.3)

    const auto half = std::max<exchange::Price>(
        1, static_cast<exchange::Price>(std::llround(static_cast<double>(config.base_half_spread) * m.spread)));
    const auto skew = static_cast<exchange::Price>(
        std::llround(config.skew_ticks_per_share * static_cast<double>(position - target)));

    exchange::Price bid_price = fair - half - skew;
    exchange::Price ask_price = fair + half - skew;

    // Maker discipline (1.2): a resting quote never crosses visible non-own
    // liquidity -- clamp to one tick inside the opposite touch.
    if (visible_other_ask > 0) bid_price = std::min(bid_price, visible_other_ask - 1);
    if (visible_other_bid > 0) ask_price = std::max(ask_price, visible_other_bid + 1);

    const auto want = std::max<exchange::Qty>(
        0, static_cast<exchange::Qty>(std::llround(static_cast<double>(config.base_size) * m.size)));

    // Bid size: position headroom, then cash, then gross-exposure headroom.
    exchange::Qty bid_size = want;
    const custody::Shares pos_headroom = std::max<custody::Shares>(0, config.max_position - position);
    bid_size = std::min<exchange::Qty>(bid_size, pos_headroom);
    if (bid_price >= 1 && bid_size > 0) {
        bid_size = std::min<exchange::Qty>(bid_size, spendable / bid_price);
        bid_size = std::min<exchange::Qty>(bid_size, gross_headroom / bid_price);
    }
    if (bid_size < 0) bid_size = 0;

    // Ask size: bounded by `sellable` (may exceed held inventory,
    // opening/extending a real short, when the caller has added margin-bounded
    // shorting headroom into it -- see this function's header doc).
    exchange::Qty ask_size = std::min<exchange::Qty>(want, std::max<custody::Shares>(0, sellable));

    bool have_bid = bid_price >= 1 && bid_price <= exchange::MAX_PRICE && bid_size > 0;
    bool have_ask = ask_price >= 1 && ask_price <= exchange::MAX_PRICE && ask_size > 0;
    // Never let the MM's own two quotes cross each other (they would self-trade
    // when placed sequentially). In that degenerate case drop the bid and keep
    // the risk-reducing ask.
    if (have_bid && have_ask && bid_price >= ask_price) have_bid = false;

    if (have_bid) dq.bid = Quote{bid_price, bid_size};
    if (have_ask) dq.ask = Quote{ask_price, ask_size};
    return dq;
}

// ============================================================================
// order manager
// ============================================================================

namespace {
const std::optional<LiveQuote> kNoQuote;  // returned for a missing symbol/side
}

OrderManager::Actions OrderManager::reconcile(const custody::Symbol& symbol, const DesiredQuotes& desired,
                                              const MarketMakerConfig& config) {
    Actions actions;
    Slots& slots = slots_[symbol];

    auto handle = [&](std::optional<LiveQuote>& live, const std::optional<Quote>& want,
                      std::vector<Quote>& place) {
        if (!want) {
            if (live) {
                actions.cancels.push_back(live->id);
                live.reset();
            }
            return;
        }
        if (live && !live->unwind &&
            std::llabs(live->price - want->price) <= config.requote_tolerance_ticks &&
            static_cast<double>(live->remaining) >= config.refresh_remaining_fraction * static_cast<double>(want->size)) {
            return;  // keep it: within tolerance and still substantial -> hold queue position (1.2)
        }
        if (live) {
            actions.cancels.push_back(live->id);
            live.reset();
        }
        place.push_back(*want);
    };

    handle(slots.bid, desired.bid, actions.place_bid);
    handle(slots.ask, desired.ask, actions.place_ask);
    return actions;
}

std::vector<exchange::OrderId> OrderManager::cancel_all() {
    std::vector<exchange::OrderId> ids;
    for (auto& [symbol, slots] : slots_) {
        if (slots.bid) {
            ids.push_back(slots.bid->id);
            slots.bid.reset();
        }
        if (slots.ask) {
            ids.push_back(slots.ask->id);
            slots.ask.reset();
        }
    }
    return ids;
}

void OrderManager::on_placed(const custody::Symbol& symbol, exchange::Side side, exchange::OrderId id,
                             exchange::Price price, exchange::Qty placed, exchange::Qty rested, bool unwind) {
    Slots& slots = slots_[symbol];
    std::optional<LiveQuote>& slot = side == exchange::Side::Buy ? slots.bid : slots.ask;
    if (rested > 0) {
        slot = LiveQuote{id, price, placed, rested, unwind};
    } else {
        slot.reset();  // fully filled on entry (an unwind taker) -- nothing rests
    }
}

void OrderManager::on_fill(exchange::OrderId id, exchange::Qty qty) {
    for (auto& [symbol, slots] : slots_) {
        for (std::optional<LiveQuote>* slot : {&slots.bid, &slots.ask}) {
            if (*slot && (*slot)->id == id) {
                (*slot)->remaining -= qty;
                if ((*slot)->remaining <= 0) slot->reset();
                return;
            }
        }
    }
    throw std::runtime_error("OrderManager::on_fill: no tracked order " + std::to_string(id));
}

const std::optional<LiveQuote>& OrderManager::bid(const custody::Symbol& symbol) const {
    auto it = slots_.find(symbol);
    return it == slots_.end() ? kNoQuote : it->second.bid;
}
const std::optional<LiveQuote>& OrderManager::ask(const custody::Symbol& symbol) const {
    auto it = slots_.find(symbol);
    return it == slots_.end() ? kNoQuote : it->second.ask;
}

custody::Cents OrderManager::open_bid_notional() const {
    custody::Cents total = 0;
    for (const auto& [symbol, slots] : slots_) {
        if (slots.bid) total += custody::notional_cents(slots.bid->price, slots.bid->remaining);
    }
    return total;
}

std::size_t OrderManager::live_order_count() const {
    std::size_t count = 0;
    for (const auto& [symbol, slots] : slots_) {
        count += (slots.bid ? 1u : 0u) + (slots.ask ? 1u : 0u);
    }
    return count;
}

// ============================================================================
// P&L ledger (FIFO lots, integer cents)
// ============================================================================

void PnlLedger::on_fill(const custody::Symbol& symbol, exchange::Side side, exchange::Price price,
                        exchange::Qty qty, bool adverse_marked) {
    if (qty <= 0) return;
    auto& lots = lots_[symbol];
    if (side == exchange::Side::Buy) {
        cash_flow_ -= custody::notional_cents(price, qty);
    } else {
        cash_flow_ += custody::notional_cents(price, qty);
    }

    // FIFO, oldest first: a buy first covers any existing SHORT lots (negative
    // qty), a sell first closes any existing LONG lots (positive qty) --
    // plain long/flat logic, generalized: whatever remains after that
    // opens or extends a lot in THIS fill's own direction (a short lot for a
    // sell beyond current longs), where it used to be silently dropped as
    // "unreachable" under the no-short discipline.
    exchange::Qty remaining = qty;
    while (remaining > 0 && !lots.empty()) {
        Lot& lot = lots.front();
        const bool lot_is_short = lot.qty < 0;
        if (side == exchange::Side::Buy && !lot_is_short) break;  // nothing to cover; go open a long lot
        if (side == exchange::Side::Sell && lot_is_short) break;  // nothing to close; go open a short lot
        const custody::Shares lot_abs = lot_is_short ? -lot.qty : lot.qty;
        const auto matched = static_cast<exchange::Qty>(std::min<custody::Shares>(lot_abs, remaining));
        if (side == exchange::Side::Sell) {
            realized_ += custody::notional_cents(price - lot.price, matched);  // closing a long
        } else {
            realized_ += custody::notional_cents(lot.price - price, matched);  // covering a short
        }
        lot.qty += lot_is_short ? matched : -matched;
        remaining -= matched;
        if (lot.qty == 0) lots.pop_front();
    }
    if (remaining > 0) {
        lots.push_back(Lot{price, side == exchange::Side::Buy ? remaining : -remaining});
    }

    if (adverse_marked) marks_[symbol].push_back(AdverseMark{side, price, qty});
}

void PnlLedger::on_dividend(custody::Cents amount) { dividends_ += amount; }

void PnlLedger::on_fee(custody::Cents amount) {
    cash_flow_ -= amount;
    realized_ -= amount;
    fees_ += amount;
}

namespace {
// A single marked fill's signed exposure to informed flow: a buy that later
// trades below its price, or a sell that later trades above, was picked off.
custody::Cents score_mark(exchange::Side side, exchange::Price price, exchange::Qty qty,
                          exchange::Price reference) {
    return side == exchange::Side::Buy ? custody::notional_cents(reference - price, qty)
                                       : custody::notional_cents(price - reference, qty);
}
}  // namespace

void PnlLedger::settle_adverse(const custody::Symbol& symbol, exchange::Price reference) {
    auto it = marks_.find(symbol);
    if (it == marks_.end()) return;
    for (const AdverseMark& mark : it->second) {
        adverse_ += score_mark(mark.side, mark.price, mark.qty, reference);
    }
    marks_.erase(it);
}

custody::Cents PnlLedger::mark_to_market(const std::map<custody::Symbol, exchange::Price>& marks) const {
    custody::Cents total = 0;
    for (const auto& [symbol, lots] : lots_) {
        auto mark = marks.find(symbol);
        if (mark == marks.end()) continue;
        for (const Lot& lot : lots) total += custody::notional_cents(mark->second - lot.price, lot.qty);
    }
    return total;
}

custody::Cents PnlLedger::adverse_selection(const std::map<custody::Symbol, exchange::Price>& marks) const {
    custody::Cents total = adverse_;
    for (const auto& [symbol, symbol_marks] : marks_) {
        auto mark = marks.find(symbol);
        if (mark == marks.end()) continue;
        for (const AdverseMark& m : symbol_marks) total += score_mark(m.side, m.price, m.qty, mark->second);
    }
    return total;
}

custody::Shares PnlLedger::position(const custody::Symbol& symbol) const {
    auto it = lots_.find(symbol);
    if (it == lots_.end()) return 0;
    custody::Shares total = 0;
    for (const Lot& lot : it->second) total += lot.qty;
    return total;
}

// ============================================================================
// risk manager
// ============================================================================

bool RiskManager::check_kill_switch(custody::Cents session_pnl) {
    if (!halted_ && session_pnl <= -config_.loss_limit) {
        halted_ = true;
        return true;  // fired exactly at the crossing
    }
    return false;
}

custody::Shares RiskManager::unwind_trigger() const {
    return static_cast<custody::Shares>(
        std::llround(config_.unwind_trigger_fraction * static_cast<double>(config_.max_position)));
}

custody::Shares RiskManager::unwind_release_target() const {
    return static_cast<custody::Shares>(
        std::llround(config_.unwind_release_fraction * static_cast<double>(config_.max_position)));
}

custody::Cents RiskManager::gross_exposure(const std::map<custody::Symbol, custody::Shares>& positions,
                                           const std::map<custody::Symbol, exchange::Price>& marks) const {
    custody::Cents gross = 0;
    for (const auto& [symbol, qty] : positions) {
        auto mark = marks.find(symbol);
        if (mark == marks.end() || qty == 0) continue;
        gross += std::llabs(custody::notional_cents(mark->second, qty));
    }
    return gross;
}

custody::Shares RiskManager::max_additional_short(const custody::Symbol& symbol, custody::Cents cash,
                                                   const std::map<custody::Symbol, custody::Shares>& positions,
                                                   const std::map<custody::Symbol, exchange::Price>& marks,
                                                   const custody::MarginConfig& margin_cfg) const {
    auto price_it = marks.find(symbol);
    if (price_it == marks.end() || price_it->second <= 0) return 0;
    const exchange::Price price = price_it->second;

    custody::Cents equity = cash;
    custody::Cents current_short_liability = 0;
    for (const auto& [sym, qty] : positions) {
        if (qty == 0) continue;
        auto mark = marks.find(sym);
        const exchange::Price p = mark == marks.end() ? 0 : mark->second;
        equity += custody::notional_cents(p, qty);
        if (qty < 0) current_short_liability += custody::notional_cents(p, -qty);
    }

    // Same formula as custody::max_additional_short, applied to the MM's own
    // echoed state rather than a live ledger (see the header comment).
    const double budget = static_cast<double>(equity) / (1.0 + margin_cfg.initial_buffer) -
                         static_cast<double>(current_short_liability);
    if (budget <= 0.0) return 0;
    return static_cast<custody::Shares>(budget / static_cast<double>(price));
}

// ============================================================================
// report
// ============================================================================

std::string MarketMakerReport::canonical() const {
    std::ostringstream out;
    out << "market_maker:\n";
    out << "  pnl: realized_spread=" << realized_spread << " inventory_mtm=" << inventory_mtm
        << " dividends=" << dividends << " fees_paid=" << fees_paid << " session_pnl=" << session_pnl
        << "\n";
    out << "  adverse_selection=" << adverse_selection << " kill_switch=" << (kill_switch_fired ? "FIRED" : "no")
        << " unwinds=" << unwinds << "\n";
    out << "  quotes: placed=" << quotes_placed << " cancelled=" << quotes_cancelled
        << " maker_volume=" << maker_volume << " taker_volume=" << taker_volume << "\n";
    out << "  final: cash=" << final_cash << " net_worth=" << final_net_worth << "\n";
    return out.str();
}

// ============================================================================
// engine
// ============================================================================

MarketMakerEngine::MarketMakerEngine(MarketMakerConfig config,
                                     const std::vector<custody::Fixture>& fixtures,
                                     std::uint32_t total_gameweeks, bool verbose)
    : config_(config),
      calendar_(fixtures),
      fair_value_(config.ewma_alpha, config.midpoint_blend),
      risk_(config),
      total_gameweeks_(total_gameweeks == 0 ? 1 : total_gameweeks),
      verbose_(verbose) {}

void MarketMakerEngine::begin_round(std::uint32_t gameweek) {
    gameweek_ = gameweek;
    ++round_;
}

void MarketMakerEngine::on_trade(const custody::Symbol& symbol, exchange::Price price) {
    fair_value_.on_trade(symbol, price);
    marks_[symbol] = price;
    auto it = settling_.find(symbol);
    if (it != settling_.end() && it->second.active) ++it->second.trades_since;
}

void MarketMakerEngine::on_result(const custody::Symbol& home, const custody::Symbol& away) {
    calendar_.on_result(home, away);
    for (const custody::Symbol& s : {home, away}) {
        settling_[s] = Settling{/*active=*/true, /*result_round=*/round_, /*trades_since=*/0};
    }
}

void MarketMakerEngine::on_own_fill(const custody::Symbol& symbol, exchange::Side side, exchange::Price price,
                                    exchange::Qty qty, exchange::OrderId order_id, bool taker,
                                    std::int64_t now) {
    pnl_.on_fill(symbol, side, price, qty, adverse_marked(symbol, now));
    if (taker) {
        taker_volume_ += qty;
    } else {
        maker_volume_ += qty;
        orders_.on_fill(order_id, qty);
    }
}

void MarketMakerEngine::on_order_placed(const custody::Symbol& symbol, exchange::Side side,
                                        exchange::OrderId id, exchange::Price price, exchange::Qty placed,
                                        exchange::Qty rested) {
    const bool unwind = side == exchange::Side::Sell && pending_unwind_.erase(symbol) > 0;
    orders_.on_placed(symbol, side, id, price, placed, rested, unwind);
}

void MarketMakerEngine::on_dividend(custody::Cents amount) { pnl_.on_dividend(amount); }

void MarketMakerEngine::on_fee(custody::Cents amount) { pnl_.on_fee(amount); }

bool MarketMakerEngine::adverse_marked(const custody::Symbol& symbol, std::int64_t now) const {
    // A fill is at risk of adverse selection exactly when the MM is at an
    // informational DISADVANTAGE. In this world beliefs are strictly
    // isolated, so nobody has an edge BEFORE a result -- the disadvantage is the
    // window AFTER the whistle, when result-informed bots trade but the MM's
    // fair value (EWMA) has not yet absorbed the new level. That is the
    // maximally-exposed IN_MATCH stretch and the POST_RESULT settling window;
    // quotes filled here are what the match-window state machine defends.
    if (calendar_.in_match(symbol, now)) return true;
    auto it = settling_.find(symbol);
    return it != settling_.end() && it->second.active;
}

custody::Shares MarketMakerEngine::glide_target(const custody::Symbol& symbol) const {
    auto it = seed_target_.find(symbol);
    if (it == seed_target_.end()) return 0;
    // Inventory-neutral mode: the target is flat everywhere, always -- the MM
    // takes no structural position and supports asks via shorting instead.
    if (config_.inventory_neutral) return 0;
    // Linear glide from the seeded inventory to zero by the final gameweek: the
    // target is a declining path as IPO inventory distributes out.
    const std::uint32_t g = std::min(gameweek_, total_gameweeks_);
    const std::int64_t remaining = static_cast<std::int64_t>(total_gameweeks_) - static_cast<std::int64_t>(g);
    const std::int64_t span = std::max<std::int64_t>(1, static_cast<std::int64_t>(total_gameweeks_) - 1);
    custody::Shares target = static_cast<custody::Shares>(std::llround(
        static_cast<double>(it->second) * static_cast<double>(remaining) / static_cast<double>(span)));
    return std::max<custody::Shares>(0, target);
}

custody::Shares MarketMakerEngine::target_position(const custody::Symbol& symbol) const {
    return glide_target(symbol);
}

QuoteWindowState MarketMakerEngine::window_state(const custody::Symbol& symbol, std::int64_t now) const {
    if (calendar_.in_match(symbol, now)) return QuoteWindowState::InMatch;
    auto it = settling_.find(symbol);
    if (it != settling_.end() && it->second.active) return QuoteWindowState::PostResult;
    const std::int64_t s = calendar_.seconds_to_kickoff(symbol, now);
    if (s >= 0 && s <= config_.pre_match_window_s) return QuoteWindowState::PreMatch;
    return QuoteWindowState::Normal;
}

custody::Cents MarketMakerEngine::expected_cash() const {
    return starting_cash_ + pnl_.cash_flow() + pnl_.dividends();
}

void MarketMakerEngine::append_log(MarketMakerDecision& decision, std::string line, bool critical) const {
    if (verbose_ || critical) decision.log.push_back(std::move(line));
}

MarketMakerDecision MarketMakerEngine::initial_inventory(const std::vector<QuoteObservation>& observations,
                                                         custody::Cents cash) {
    MarketMakerDecision decision;
    starting_cash_ = cash;
    seeded_ = true;

    // Inventory-neutral mode buys no opening inventory: it starts flat and
    // supports both sides of its quotes from zero, using shorting for asks.
    if (config_.inventory_neutral) return decision;

    // Seed like the underwriter: buy up to seed_qty of every symbol from
    // the visible IPO ask, capped in total by seed_cash_fraction of cash. The
    // seeded quantity anchors each symbol's target glide.
    custody::Cents budget = static_cast<custody::Cents>(
        std::llround(config_.seed_cash_fraction * static_cast<double>(std::max<custody::Cents>(0, cash))));
    for (const QuoteObservation& obs : observations) {
        const exchange::Price ask = obs.best_ask;
        if (ask < 1 || obs.best_ask_qty <= 0) continue;
        exchange::Qty qty = std::min<exchange::Qty>(config_.seed_qty, obs.best_ask_qty);
        qty = std::min<exchange::Qty>(qty, budget / ask);
        if (qty <= 0) continue;
        budget -= custody::notional_cents(ask, qty);
        seed_target_[obs.symbol] = qty;
        decision.orders.push_back(OrderIntent{obs.symbol, exchange::Side::Buy, ask, qty});
        append_log(decision, "mm seed " + obs.symbol + " buy " + std::to_string(qty) + " @ " +
                                 std::to_string(ask),
                   /*critical=*/false);
    }
    return decision;
}

MarketMakerDecision MarketMakerEngine::decide(std::int64_t now,
                                              const std::vector<QuoteObservation>& observations,
                                              const std::map<custody::Symbol, custody::Shares>& positions,
                                              custody::Cents cash, const custody::MarginConfig* margin_cfg) {
    MarketMakerDecision decision;

    // Continuous differential check (same discipline as the shadow book for
    // bots): the engine's own FIFO position and derived cash must match the
    // ledger echo exactly, every turn.
    for (const QuoteObservation& obs : observations) {
        const custody::Shares ledger_pos = positions.count(obs.symbol) ? positions.at(obs.symbol) : 0;
        if (pnl_.position(obs.symbol) != ledger_pos) {
            throw std::runtime_error("market_maker: position divergence for " + obs.symbol + " (engine " +
                                     std::to_string(pnl_.position(obs.symbol)) + ", ledger " +
                                     std::to_string(ledger_pos) + ")");
        }
    }
    if (expected_cash() != cash) {
        throw std::runtime_error("market_maker: cash divergence (engine " + std::to_string(expected_cash()) +
                                 ", ledger " + std::to_string(cash) + ")");
    }

    // Risk first, always (3.4): the kill switch is checked before any quote.
    const custody::Cents session_pnl = pnl_.realized() + pnl_.mark_to_market(marks_) + pnl_.dividends();
    if (risk_.check_kill_switch(session_pnl)) {
        kill_switch_fired_ = true;
        decision.cancels = orders_.cancel_all();
        quotes_cancelled_ += decision.cancels.size();
        append_log(decision,
                   "mm KILL SWITCH: session_pnl=" + std::to_string(session_pnl) + " <= -" +
                       std::to_string(config_.loss_limit) + "; cancelling all " +
                       std::to_string(decision.cancels.size()) + " orders and halting",
                   /*critical=*/true);
        return decision;
    }
    if (risk_.halted()) return decision;  // stays down until an explicit restart()

    // Advance post-result settling and score adverse marks once fair value has
    // re-converged (2.6): the symbol's marked fills are graded against where
    // price settled, then cleared.
    for (auto& [symbol, settling] : settling_) {
        if (!settling.active) continue;
        const bool by_trades = settling.trades_since >= config_.post_result_min_trades;
        const bool by_rounds =
            static_cast<int>(round_ - settling.result_round) >= config_.post_result_settle_rounds;
        if (by_trades || by_rounds) {
            settling.active = false;
            auto mark = marks_.find(symbol);
            if (mark != marks_.end()) pnl_.settle_adverse(symbol, mark->second);
        }
    }

    const custody::Cents gross = risk_.gross_exposure(positions, marks_);
    const custody::Cents gross_headroom = std::max<custody::Cents>(0, config_.max_gross_exposure - gross);
    const auto symbol_count = std::max<std::size_t>(1, observations.size());
    const custody::Cents per_symbol_cash =
        std::max<custody::Cents>(0, cash) / static_cast<custody::Cents>(symbol_count);

    for (const QuoteObservation& obs : observations) {
        const custody::Symbol& symbol = obs.symbol;
        const custody::Shares position = positions.count(symbol) ? positions.at(symbol) : 0;
        const QuoteWindowState window = window_state(symbol, now);
        const custody::Shares target = glide_target(symbol);
        const std::optional<LiveQuote>& own_bid = orders_.bid(symbol);
        const std::optional<LiveQuote>& own_ask = orders_.ask(symbol);
        const exchange::Price fair = fair_value_.fair(obs, own_bid, own_ask);

        // Inventory unwind (2.4): a position past the trigger is reduced by
        // TAKING liquidity -- an explicit, logged, rare action, never something
        // the normal quoting loop slides into.
        const exchange::Price hittable_bid = other_best_bid(obs, own_bid);
        if (position >= risk_.unwind_trigger() && hittable_bid > 0) {
            const custody::Shares release = risk_.unwind_release_target();
            const custody::Shares reduce = std::min<custody::Shares>(position - release, position);
            if (reduce > 0) {
                // Cancel this symbol's resting quotes -- we are taking, not making.
                const OrderManager::Actions cancels = orders_.reconcile(symbol, DesiredQuotes{}, config_);
                for (exchange::OrderId id : cancels.cancels) decision.cancels.push_back(id);
                quotes_cancelled_ += cancels.cancels.size();

                const exchange::Price price =
                    std::max<exchange::Price>(1, hittable_bid - config_.unwind_cross_ticks);
                decision.orders.push_back(OrderIntent{symbol, exchange::Side::Sell, price, reduce});
                pending_unwind_.insert(symbol);
                ++unwinds_;
                append_log(decision,
                           "mm UNWIND " + symbol + ": position " + std::to_string(position) +
                               " >= trigger " + std::to_string(risk_.unwind_trigger()) + "; sell " +
                               std::to_string(reduce) + " @ " + std::to_string(price),
                           /*critical=*/true);
                continue;
            }
        }

        // An ask may size beyond held inventory into a real short,
        // bounded by initial margin -- the MM is subject to the identical
        // maintenance requirements as any account (no exemption). null
        // margin_cfg reproduces the plain no-short bound exactly.
        const custody::Shares shortable =
            margin_cfg != nullptr ? risk_.max_additional_short(symbol, cash, positions, marks_, *margin_cfg) : 0;
        DesiredQuotes desired = desired_quotes(config_, fair, position, target, window, per_symbol_cash,
                                               /*sellable=*/position + shortable, gross_headroom, hittable_bid,
                                               other_best_ask(obs, own_ask));

        const OrderManager::Actions actions = orders_.reconcile(symbol, desired, config_);
        for (exchange::OrderId id : actions.cancels) decision.cancels.push_back(id);
        quotes_cancelled_ += actions.cancels.size();
        for (const Quote& q : actions.place_bid)
            decision.orders.push_back(OrderIntent{symbol, exchange::Side::Buy, q.price, q.size});
        for (const Quote& q : actions.place_ask)
            decision.orders.push_back(OrderIntent{symbol, exchange::Side::Sell, q.price, q.size});
        quotes_placed_ += actions.place_bid.size() + actions.place_ask.size();

        if (verbose_ && (!actions.place_bid.empty() || !actions.place_ask.empty())) {
            std::ostringstream line;
            line << "mm quote " << symbol << " [" << window_name(window) << "] fair=" << fair
                 << " pos=" << position << " tgt=" << target;
            if (!actions.place_bid.empty())
                line << " bid=" << actions.place_bid.front().size << "@" << actions.place_bid.front().price;
            if (!actions.place_ask.empty())
                line << " ask=" << actions.place_ask.front().size << "@" << actions.place_ask.front().price;
            append_log(decision, line.str(), /*critical=*/false);
        }
    }
    return decision;
}

MarketMakerReport MarketMakerEngine::report(
    const std::map<custody::Symbol, exchange::Price>& final_marks) const {
    MarketMakerReport r;
    r.realized_spread = pnl_.realized();
    r.inventory_mtm = pnl_.mark_to_market(final_marks);
    r.dividends = pnl_.dividends();
    r.adverse_selection = pnl_.adverse_selection(final_marks);
    r.fees_paid = pnl_.fees();
    r.session_pnl = r.realized_spread + r.inventory_mtm + r.dividends;
    r.kill_switch_fired = kill_switch_fired_;
    r.unwinds = unwinds_;
    r.quotes_placed = quotes_placed_;
    r.quotes_cancelled = quotes_cancelled_;
    r.maker_volume = maker_volume_;
    r.taker_volume = taker_volume_;
    return r;
}

}  // namespace exchange::sim
