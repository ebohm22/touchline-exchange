#include "exchange/custody/custody_ledger.hpp"

#include <utility>

namespace exchange::custody {

CustodyLedger::CustodyLedger(PersistentStore& store, EconomyConfig economy)
    : store_(store), economy_(economy) {
    // Rebuild in-memory state from durable storage. A fresh (NullStore or empty
    // SQLite) start yields empty maps; a restart restores exactly what was
    // persisted, including the processed-fill dedupe set so replays are no-ops.
    cash_ = store_.load_cash();
    issuance_ = store_.load_issuance();
    for (const auto& pos : store_.load_positions()) {
        positions_[pos.account][pos.symbol] = pos.qty;
    }
    for (const auto& pf : store_.load_processed_fills()) {
        processed_.insert(dedupe_key(pf.symbol, pf.fill_seq, pf.side));
    }
    pool_.balance = store_.load_pool_balance();
}

void CustodyLedger::open_account(AccountId account, Cents starting_cash) {
    std::lock_guard<std::mutex> lock(mutex_);
    cash_[account] = starting_cash;
    store_.set_cash(account, starting_cash);
}

void CustodyLedger::issue_shares(AccountId account, const Symbol& symbol, Shares qty) {
    std::lock_guard<std::mutex> lock(mutex_);
    positions_[account][symbol] += qty;
    issuance_[symbol] += qty;
    store_.set_position(account, symbol, positions_[account][symbol]);
    store_.set_issuance(symbol, issuance_[symbol]);
}

void CustodyLedger::apply_account_fill(const AccountFill& fill) {
    std::lock_guard<std::mutex> lock(mutex_);

    const std::string key = dedupe_key(fill.symbol, fill.fill_seq, fill.side);
    if (!processed_.insert(key).second) {
        return;  // already applied -- idempotent on (symbol, fill_seq, side)
    }
    store_.record_processed_fill(fill.symbol, fill.fill_seq, fill.side);

    const Cents proceeds = notional_cents(fill.price, fill.qty);
    Cents& cash = cash_[fill.account];
    Shares& pos = positions_[fill.account][fill.symbol];
    if (fill.side == exchange::Side::Buy) {
        cash -= proceeds;
        pos += fill.qty;
    } else {
        cash += proceeds;
        pos -= fill.qty;
    }
    // The transaction fee (both sides) + the house's IPO-proceeds
    // diversion move cash from this account into the pool -- a no-op when the
    // economy config is all-zero, so existing callers/tests are unchanged.
    apply_fee_and_diversion_locked(fill, proceeds, cash);
    // Note: share reservations (short-sell prevention) are released explicitly by
    // the gateway across a sell order's whole lifecycle (fill / cancel / reject),
    // not here -- the ledger only owns the reserve/release primitives, so the
    // house's own attributed sells (which never reserve) need no special-casing.
    store_.set_cash(fill.account, cash);
    store_.set_position(fill.account, fill.symbol, pos);
}

void CustodyLedger::apply_fee_and_diversion_locked(const AccountFill& fill, Cents proceeds, Cents& cash) {
    Cents to_pool = 0;
    // The flat transaction fee, charged to whichever account this fill side
    // belongs to (so both counterparties of a trade pay, each on its own side).
    to_pool += bps_amount(proceeds, economy_.transaction_fee_bps);
    // The house/underwriter's IPO sales additionally divert a slice of the sale
    // proceeds into the pool -- seeding it from the market's own initial capital
    // Only the house's SELL side.
    if (fill.account == HOUSE_ACCOUNT && fill.side == exchange::Side::Sell) {
        to_pool += bps_amount(proceeds, economy_.ipo_proceeds_pool_bps);
    }
    if (to_pool == 0) return;
    cash -= to_pool;
    pool_.balance += to_pool;
    store_.set_pool_balance(pool_.balance);
}

void CustodyLedger::credit_cash(AccountId account, Cents amount) {
    std::lock_guard<std::mutex> lock(mutex_);
    Cents& cash = cash_[account];
    cash += amount;
    store_.set_cash(account, cash);
}

void CustodyLedger::set_position_to_zero(AccountId account, const Symbol& symbol) {
    std::lock_guard<std::mutex> lock(mutex_);
    positions_[account][symbol] = 0;
    store_.set_position(account, symbol, 0);
}

void CustodyLedger::settle_dividend(AccountId account, Cents account_delta) {
    std::lock_guard<std::mutex> lock(mutex_);
    Cents& cash = cash_[account];
    cash += account_delta;
    pool_.balance -= account_delta;  // conserving: Σ cash + pool unchanged
    store_.set_cash(account, cash);
    store_.set_pool_balance(pool_.balance);
}

Cents CustodyLedger::dividend_pool_balance() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_.balance;
}

Cents CustodyLedger::total_system_cash() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Cents total = pool_.balance;
    for (const auto& [account, cents] : cash_) total += cents;
    return total;
}

Cents CustodyLedger::equity_locked(AccountId account, const PriceOracle& prices) const {
    Cents equity = 0;
    if (auto it = cash_.find(account); it != cash_.end()) equity = it->second;
    if (auto ait = positions_.find(account); ait != positions_.end()) {
        for (const auto& [symbol, qty] : ait->second) {
            if (qty != 0) equity += notional_cents(prices.last_price(symbol), qty);
        }
    }
    return equity;
}

Shares CustodyLedger::aggregate_prospective_short_excluding_locked(const Symbol& symbol,
                                                                   AccountId excluding) const {
    // An account with an in-flight short-opening reservation but no fill yet
    // has a reserved_ entry with NO corresponding positions_ entry -- so the
    // set of accounts to consider is the union of both maps' keys for this
    // symbol, not positions_ alone.
    std::unordered_set<AccountId> accounts;
    for (const auto& [account, by_symbol] : positions_) {
        if (by_symbol.count(symbol) != 0) accounts.insert(account);
    }
    for (const auto& [account, by_symbol] : reserved_) {
        if (by_symbol.count(symbol) != 0) accounts.insert(account);
    }

    Shares total = 0;
    for (AccountId account : accounts) {
        if (account == excluding) continue;
        Shares held = 0;
        if (auto ait = positions_.find(account); ait != positions_.end()) {
            if (auto sit = ait->second.find(symbol); sit != ait->second.end()) held = sit->second;
        }
        Shares res = 0;
        if (auto rit = reserved_.find(account); rit != reserved_.end()) {
            if (auto rsit = rit->second.find(symbol); rsit != rit->second.end()) res = rsit->second;
        }
        const Shares netted = held - res;
        if (netted < 0) total += -netted;
    }
    return total;
}

ReserveOutcome CustodyLedger::try_reserve_sell(AccountId account, const Symbol& symbol, Shares qty,
                                               const PriceOracle* prices, const MarginConfig* cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (qty <= 0) return ReserveOutcome::ShortingDisabled;

    Shares held = 0;
    if (auto ait = positions_.find(account); ait != positions_.end()) {
        if (auto sit = ait->second.find(symbol); sit != ait->second.end()) held = sit->second;
    }
    Shares& res = reserved_[account][symbol];
    const Shares resulting = held - res - qty;

    if (resulting >= 0) {
        res += qty;
        return ReserveOutcome::Ok;
    }

    // This sell would open or increase a short.
    if (prices == nullptr || cfg == nullptr) return ReserveOutcome::ShortingDisabled;

    const Cents equity = equity_locked(account, *prices);

    // Every symbol this account holds a position OR a reservation in (union of
    // both maps' keys, same reasoning as aggregate_prospective_short_excluding_locked:
    // an in-flight short-opening reservation may have no positions_ entry yet).
    std::unordered_set<Symbol> symbols_to_check{symbol};
    if (auto ait = positions_.find(account); ait != positions_.end()) {
        for (const auto& [sym, held_qty] : ait->second) {
            (void)held_qty;
            symbols_to_check.insert(sym);
        }
    }
    if (auto rit = reserved_.find(account); rit != reserved_.end()) {
        for (const auto& [sym, reserved_qty] : rit->second) {
            (void)reserved_qty;
            symbols_to_check.insert(sym);
        }
    }

    Cents prospective_short_liability = 0;
    for (const auto& sym : symbols_to_check) {
        Shares netted;
        if (sym == symbol) {
            netted = resulting;
        } else {
            Shares held_other = 0;
            if (auto ait = positions_.find(account); ait != positions_.end()) {
                if (auto sit = ait->second.find(sym); sit != ait->second.end()) held_other = sit->second;
            }
            Shares res_other = 0;
            if (auto rit = reserved_.find(account); rit != reserved_.end()) {
                if (auto rsit = rit->second.find(sym); rsit != rit->second.end()) res_other = rsit->second;
            }
            netted = held_other - res_other;
        }
        if (netted < 0) prospective_short_liability += notional_cents(prices->last_price(sym), -netted);
    }

    const auto required_equity = static_cast<double>(prospective_short_liability) * (1.0 + cfg->initial_buffer);
    if (static_cast<double>(equity) < required_equity) return ReserveOutcome::InsufficientMargin;

    const Shares other_accounts_short = aggregate_prospective_short_excluding_locked(symbol, account);
    const Shares this_account_short = -resulting;
    const auto prospective_aggregate_short = static_cast<double>(other_accounts_short + this_account_short);
    Shares symbol_issued = 0;
    if (auto iit = issuance_.find(symbol); iit != issuance_.end()) symbol_issued = iit->second;
    const auto cap_limit = static_cast<double>(symbol_issued) * cfg->short_interest_cap_fraction;
    if (prospective_aggregate_short > cap_limit) return ReserveOutcome::ShortInterestCapExceeded;

    res += qty;
    return ReserveOutcome::Ok;
}

Shares CustodyLedger::short_interest(const Symbol& symbol) const {
    std::lock_guard<std::mutex> lock(mutex_);
    Shares total = 0;
    for (const auto& [account, by_symbol] : positions_) {
        auto sit = by_symbol.find(symbol);
        if (sit != by_symbol.end() && sit->second < 0) total += -sit->second;
    }
    return total;
}

void CustodyLedger::release_reservation(AccountId account, const Symbol& symbol, Shares qty) {
    std::lock_guard<std::mutex> lock(mutex_);
    Shares& res = reserved_[account][symbol];
    res -= qty;
    if (res < 0) res = 0;
}

Cents CustodyLedger::cash(AccountId account) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = cash_.find(account);
    return it == cash_.end() ? 0 : it->second;
}

Shares CustodyLedger::position(AccountId account, const Symbol& symbol) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto ait = positions_.find(account);
    if (ait == positions_.end()) return 0;
    auto sit = ait->second.find(symbol);
    return sit == ait->second.end() ? 0 : sit->second;
}

Shares CustodyLedger::issued(const Symbol& symbol) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = issuance_.find(symbol);
    return it == issuance_.end() ? 0 : it->second;
}

Shares CustodyLedger::reserved(AccountId account, const Symbol& symbol) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto ait = reserved_.find(account);
    if (ait == reserved_.end()) return 0;
    auto sit = ait->second.find(symbol);
    return sit == ait->second.end() ? 0 : sit->second;
}

Shares CustodyLedger::available(AccountId account, const Symbol& symbol) const {
    std::lock_guard<std::mutex> lock(mutex_);
    Shares held = 0;
    if (auto ait = positions_.find(account); ait != positions_.end()) {
        if (auto sit = ait->second.find(symbol); sit != ait->second.end()) held = sit->second;
    }
    Shares res = 0;
    if (auto ait = reserved_.find(account); ait != reserved_.end()) {
        if (auto sit = ait->second.find(symbol); sit != ait->second.end()) res = sit->second;
    }
    return held - res;
}

std::vector<Position> CustodyLedger::all_positions(AccountId account) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Position> out;
    auto ait = positions_.find(account);
    if (ait == positions_.end()) return out;
    for (const auto& [symbol, qty] : ait->second) {
        if (qty != 0) out.push_back(Position{account, symbol, qty});
    }
    return out;
}

std::vector<Position> CustodyLedger::all_nonzero_positions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Position> out;
    for (const auto& [account, by_symbol] : positions_) {
        for (const auto& [symbol, qty] : by_symbol) {
            if (qty != 0) out.push_back(Position{account, symbol, qty});
        }
    }
    return out;
}

NetWorth CustodyLedger::net_worth(AccountId account, const PriceOracle& prices) const {
    // Snapshot cash + holdings under the lock, then value them OUTSIDE the lock:
    // PriceOracle has its own mutex, and never calling into it while holding
    // ours keeps the two locks strictly leaf-ordered (no deadlock).
    Cents cash = 0;
    std::vector<Position> holdings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = cash_.find(account); it != cash_.end()) cash = it->second;
        if (auto ait = positions_.find(account); ait != positions_.end()) {
            for (const auto& [symbol, qty] : ait->second) {
                if (qty != 0) holdings.push_back(Position{account, symbol, qty});
            }
        }
    }
    Cents holdings_value = 0;
    for (const auto& pos : holdings) {
        holdings_value += notional_cents(prices.last_price(pos.symbol), pos.qty);
    }
    return NetWorth{cash, holdings_value, cash + holdings_value};
}

IntegrityReport CustodyLedger::integrity_check(const Symbol& symbol) const {
    std::lock_guard<std::mutex> lock(mutex_);
    Shares issued = 0;
    if (auto it = issuance_.find(symbol); it != issuance_.end()) issued = it->second;

    Shares house_remaining = 0;
    Shares sum_broker = 0;
    for (const auto& [account, by_symbol] : positions_) {
        auto sit = by_symbol.find(symbol);
        if (sit == by_symbol.end()) continue;
        if (account == HOUSE_ACCOUNT) {
            house_remaining += sit->second;
        } else {
            sum_broker += sit->second;
        }
    }
    return IntegrityReport{symbol, issued, house_remaining, sum_broker,
                           issued == house_remaining + sum_broker};
}

std::vector<IntegrityReport> CustodyLedger::integrity_check_all() const {
    std::vector<Symbol> symbols;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        symbols.reserve(issuance_.size());
        for (const auto& [symbol, total] : issuance_) {
            (void)total;
            symbols.push_back(symbol);
        }
    }
    std::vector<IntegrityReport> reports;
    reports.reserve(symbols.size());
    for (const auto& symbol : symbols) reports.push_back(integrity_check(symbol));
    return reports;
}

bool CustodyLedger::integrity_ok() const {
    for (const auto& report : integrity_check_all()) {
        if (!report.balanced) return false;
    }
    return true;
}

}  // namespace exchange::custody
