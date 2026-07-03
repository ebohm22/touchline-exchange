#include "exchange/custody/margin_engine.hpp"

#include <algorithm>
#include <utility>

namespace exchange::custody {

MarginEngine::MarginEngine(CustodyLedger& ledger, const PriceOracle& prices, MarginConfig cfg)
    : ledger_(ledger), prices_(prices), cfg_(std::move(cfg)) {}

MarginState MarginEngine::compute_state_locked(AccountId account) const {
    const Cents equity = ledger_.net_worth(account, prices_).total;
    Cents short_liability = 0;
    for (const auto& pos : ledger_.all_positions(account)) {
        if (pos.qty < 0) short_liability += notional_cents(prices_.last_price(pos.symbol), -pos.qty);
    }
    const bool breached = short_liability > 0 && static_cast<double>(equity) <
                                                     static_cast<double>(short_liability) * cfg_.maintenance_ratio;
    return MarginState{equity, short_liability, breached};
}

void MarginEngine::recheck_locked(AccountId account, const Symbol& symbol, std::int64_t now_s,
                                  std::vector<std::tuple<AccountId, Symbol, MarginState>>& to_fire) {
    const MarginState st = compute_state_locked(account);
    if (!st.breached) {
        breached_.erase(account);
        breach_deadline_.erase(account);
        return;
    }
    if (breached_.count(account) != 0) return;  // already fired for this breach episode; latched

    if (cfg_.grace_window_s <= 0) {
        breached_.insert(account);
        to_fire.emplace_back(account, symbol, st);
        return;
    }
    auto it = breach_deadline_.find(account);
    if (it == breach_deadline_.end()) {
        breach_deadline_[account] = now_s + cfg_.grace_window_s;  // start the grace window, don't fire yet
        return;
    }
    if (now_s >= it->second) {
        breached_.insert(account);
        breach_deadline_.erase(it);
        to_fire.emplace_back(account, symbol, st);
    }
}

void MarginEngine::on_position_changed(AccountId account, const Symbol& symbol, std::int64_t now_s) {
    std::function<void(AccountId, const Symbol&, MarginState)> handler_copy;
    std::vector<std::tuple<AccountId, Symbol, MarginState>> to_fire;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& accounts = shorts_by_symbol_[symbol];
        if (ledger_.position(account, symbol) < 0) {
            accounts.insert(account);
        } else {
            accounts.erase(account);
        }
        recheck_locked(account, symbol, now_s, to_fire);
        handler_copy = breach_handler_;
    }
    if (handler_copy) {
        for (const auto& [acc, sym, st] : to_fire) handler_copy(acc, sym, st);
    }
}

void MarginEngine::on_price_update(const Symbol& symbol, exchange::Price /*price*/, std::int64_t now_s) {
    // The new price is read fresh from prices_ inside compute_state_locked --
    // this parameter documents what changed for the caller, not consumed
    // directly (there is no incremental/delta fast path here, deliberately:
    // at this project's scale a full recompute per affected account is
    // trivial, per the phase doc's own resource-footprint note).
    std::function<void(AccountId, const Symbol&, MarginState)> handler_copy;
    std::vector<std::tuple<AccountId, Symbol, MarginState>> to_fire;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = shorts_by_symbol_.find(symbol);
        if (it != shorts_by_symbol_.end()) {
            for (AccountId account : it->second) recheck_locked(account, symbol, now_s, to_fire);
        }
        handler_copy = breach_handler_;
    }
    if (handler_copy) {
        for (const auto& [acc, sym, st] : to_fire) handler_copy(acc, sym, st);
    }
}

void MarginEngine::on_dividend_paid(std::uint32_t /*gameweek*/, const std::vector<AccountId>& affected_accounts,
                                    std::int64_t now_s) {
    std::function<void(AccountId, const Symbol&, MarginState)> handler_copy;
    std::vector<std::tuple<AccountId, Symbol, MarginState>> to_fire;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (AccountId account : affected_accounts) {
            // The triggering symbol isn't singular for a dividend re-check (it
            // may be short several clubs); pass an empty symbol -- callers that
            // care about "which position" already have the account's full
            // MarginState and can inspect the ledger themselves.
            recheck_locked(account, Symbol{}, now_s, to_fire);
        }
        handler_copy = breach_handler_;
    }
    if (handler_copy) {
        for (const auto& [acc, sym, st] : to_fire) handler_copy(acc, sym, st);
    }
}

MarginState MarginEngine::state(AccountId account) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return compute_state_locked(account);
}

void MarginEngine::set_breach_handler(std::function<void(AccountId, const Symbol&, MarginState)> handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    breach_handler_ = std::move(handler);
}

void MarginEngine::mark_insolvent(AccountId account) {
    std::lock_guard<std::mutex> lock(mutex_);
    insolvent_.insert(account);
}

bool MarginEngine::is_insolvent(AccountId account) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return insolvent_.count(account) != 0;
}

std::vector<AccountId> MarginEngine::tracked_short_accounts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::set<AccountId> accounts;  // ordered: this is a report path
    for (const auto& [symbol, holders] : shorts_by_symbol_) {
        (void)symbol;
        accounts.insert(holders.begin(), holders.end());
    }
    return std::vector<AccountId>(accounts.begin(), accounts.end());
}

Shares max_additional_short(const CustodyLedger& ledger, const PriceOracle& prices, AccountId account,
                            const Symbol& symbol, const MarginConfig& cfg) {
    const exchange::Price price = prices.last_price(symbol);
    if (price <= 0) return 0;

    const Cents equity = ledger.net_worth(account, prices).total;
    Cents current_short_liability = 0;
    for (const auto& pos : ledger.all_positions(account)) {
        if (pos.qty < 0) current_short_liability += notional_cents(prices.last_price(pos.symbol), -pos.qty);
    }

    // equity >= (1 + initial_buffer) * (current_short_liability + qty * price)
    // => qty <= (equity / (1 + initial_buffer) - current_short_liability) / price
    const double budget =
        static_cast<double>(equity) / (1.0 + cfg.initial_buffer) - static_cast<double>(current_short_liability);
    if (budget <= 0.0) return 0;
    const auto margin_headroom = static_cast<Shares>(budget / static_cast<double>(price));

    // The gateway's try_reserve_sell also gates on the aggregate short-interest
    // cap, not just initial margin -- a client that ignores this would still
    // get rejected (and, in a lock-step harness that treats any reject as a
    // fatal shell bug, crash the run) even while comfortably within margin.
    const Shares issued = ledger.issued(symbol);
    const Shares current_aggregate_short = ledger.short_interest(symbol);
    const auto cap_limit = static_cast<Shares>(static_cast<double>(issued) * cfg.short_interest_cap_fraction);
    const Shares cap_headroom = std::max<Shares>(0, cap_limit - current_aggregate_short);

    return std::min(margin_headroom, cap_headroom);
}

bool margin_consistency_check(const CustodyLedger& ledger, const MarginEngine& engine, const PriceOracle& prices) {
    Cents engine_total = 0;
    for (AccountId account : engine.tracked_short_accounts()) {
        engine_total += engine.state(account).short_liability;
    }

    Cents ledger_total = 0;
    for (const auto& pos : ledger.all_nonzero_positions()) {
        if (pos.account == HOUSE_ACCOUNT) continue;
        if (pos.qty < 0) ledger_total += notional_cents(prices.last_price(pos.symbol), -pos.qty);
    }

    return engine_total == ledger_total;
}

}  // namespace exchange::custody
