#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

namespace exchange::custody {

// Outcome of try_reserve_sell (see below). ShortingDisabled means no
// PriceOracle/MarginConfig was supplied -- rejecting any sell beyond the held
// position, unconditionally, same as when no margin system is configured.
enum class ReserveOutcome { Ok, ShortingDisabled, InsufficientMargin, ShortInterestCapExceeded };

// Result of the standing ledger-integrity check for one symbol:
// the shares issued for a symbol must, at all times, equal the house's remaining
// inventory plus the sum of every broker's holding. balanced == false is a bug
// (a dropped or double-counted fill), caught the moment it happens.
struct IntegrityReport {
    Symbol symbol;
    Shares issued;
    Shares house_remaining;
    Shares sum_broker;   // sum over every non-house account
    bool   balanced;     // issued == house_remaining + sum_broker
};

// The custody / clearing function: the single source of truth for who owns what
// cash and how many shares of each symbol. It consumes account-attributed fills
// (one per side per trade) and NOTHING else -- it never touches the matching
// engine or the order flow directly.
//
// Concurrency: mutex-guarded. apply_account_fill() runs from multiple delivery
// threads (gateway strands, the house client's actor-thread callback); the
// short-sell precheck, net_worth, the leaderboard, and dividend snapshots are
// SYNCHRONOUS reads on those same threads. At this scale (20 symbols, a handful
// of brokers, fills at human speed) a single mutex has negligible contention and
// keeps every read consistent -- the same pattern as RecordingOutboundSink.
class CustodyLedger {
public:
    // economy defaults to all-zero (no fee, no IPO diversion), which reproduces
    // the prior behavior exactly: apply_account_fill moves only the trade's
    // own cash, the pool stays at whatever the store held (0 for a fresh start),
    // and settle_dividend is the only thing that ever touches it.
    explicit CustodyLedger(PersistentStore& store, EconomyConfig economy = {});

    // Fund a freshly-created account (or the house). Sets cash to the given
    // amount; idempotent-safe to call once per account. Called by the registry
    // at signup and by the house client at listing.
    void open_account(AccountId account, Cents starting_cash);

    // Credit shares into an account WITHOUT moving cash -- the genesis of a
    // symbol's shares (the house's IPO inventory). Recorded as issuance so the
    // integrity invariant has an independent "total issued" to check against.
    void issue_shares(AccountId account, const Symbol& symbol, Shares qty);

    // Apply one attributed fill. Idempotent on (fill_seq, side): re-applying the
    // same event (persistence replay, a redelivery) is a no-op. Buy debits
    // price*qty cash and credits qty shares; Sell does the inverse.
    void apply_account_fill(const AccountFill& fill);

    // Move cash/shares directly, outside the trading path -- used by season-end
    // relegation cash-out (credit cash, zero the position at the final price).
    // credit_cash is NOT a conserving move (it injects/removes cash, e.g.
    // relegated share value cashed out); the pool-aware settle_dividend below is
    // the conserving counterpart. Not idempotent; callers guard.
    void credit_cash(AccountId account, Cents amount);
    void set_position_to_zero(AccountId account, const Symbol& symbol);

    // --- dividend pool ---
    // The one conserving cash primitive: credit `account_delta` to the account
    // and debit the SAME amount from the pool (or the reverse when negative), in
    // one lock acquisition, so Σ(all account cash) + pool.balance is invariant
    // across it. A positive delta pays a long its dividend FROM the pool; a
    // negative delta collects a short's pay-in-lieu INTO the pool. The DividendEngine reads the pool balance, then only
    // ever pays out <= that balance, so the pool never goes negative even under
    // concurrent fee inflow (which can only raise it).
    void settle_dividend(AccountId account, Cents account_delta);
    Cents dividend_pool_balance() const;
    // Σ(cash over every account, house included) + pool.balance. The closed-
    // economy invariant checks this equals the total initial cash allocation at
    // every point during the season.
    Cents total_system_cash() const;

    // --- reservations (short-sell gate) ---
    // Atomically check-and-reserve `qty` shares for a pending sell, in one lock
    // acquisition so the accept/reject decision is atomic with the reservation
    // itself:
    //   - if the resulting position (held - already-reserved - qty) is >= 0,
    //     accept unconditionally (the plain long/flat-sell path).
    //   - otherwise this opens or increases a short: if `prices`/`cfg` are null,
    //     shorting is disabled entirely (ShortingDisabled, the same rejection as
    //     when no margin system is configured); otherwise require the account's equity to
    //     cover (1 + initial_buffer) x prospective total short liability
    //     (InsufficientMargin if not), AND the resulting aggregate short
    //     interest for `symbol` across all accounts to stay within
    //     short_interest_cap_fraction x issued shares (ShortInterestCapExceeded
    //     if not). Equity is computed under this same lock (deliberately not
    //     released before valuing, unlike net_worth()) so the whole check is
    //     atomic against concurrent reservations on any symbol.
    ReserveOutcome try_reserve_sell(AccountId account, const Symbol& symbol, Shares qty,
                                    const PriceOracle* prices, const MarginConfig* cfg);
    void release_reservation(AccountId account, const Symbol& symbol, Shares qty);

    // Aggregate ACTUAL short interest for a symbol: Σ over accounts of
    // max(0, -position). Reflects filled positions only, not in-flight
    // reservations (those are accounted for separately, internally, by
    // try_reserve_sell's own cap check).
    Shares short_interest(const Symbol& symbol) const;

    // --- reads ---
    Cents  cash(AccountId account) const;
    Shares position(AccountId account, const Symbol& symbol) const;
    Shares issued(const Symbol& symbol) const;  // total shares issued for a symbol (0 if none)
    Shares reserved(AccountId account, const Symbol& symbol) const;
    Shares available(AccountId account, const Symbol& symbol) const;  // position - reserved
    std::vector<Position> all_positions(AccountId account) const;
    // Every non-zero (account, symbol, qty) across all accounts -- the source for
    // a dividend record-date snapshot. Includes the house; callers filter it out.
    std::vector<Position> all_nonzero_positions() const;
    NetWorth net_worth(AccountId account, const PriceOracle& prices) const;

    // --- integrity ---
    IntegrityReport integrity_check(const Symbol& symbol) const;
    std::vector<IntegrityReport> integrity_check_all() const;
    bool integrity_ok() const;

private:
    // Both require mutex_ already held. equity_locked: cash + Σ qty*last_price
    // over every symbol the account holds (mirrors net_worth()'s formula, but
    // computed WITHOUT releasing the lock first -- see try_reserve_sell's
    // comment on why that's the deliberate departure here).
    Cents equity_locked(AccountId account, const PriceOracle& prices) const;
    // Aggregate prospective short interest for `symbol` across every account
    // EXCEPT `excluding`, using each account's reservation-adjusted position
    // (position - reserved), i.e. "if every outstanding reservation on this
    // symbol fills, how short would it be" -- this is what the cap check must
    // compare against to avoid a cross-account TOCTOU.
    Shares aggregate_prospective_short_excluding_locked(const Symbol& symbol, AccountId excluding) const;

    // The globally-unique dedupe key for one applied fill. fill_seq is only unique
    // within a symbol's engine (each MatchingEngine has its own sequence), so the
    // symbol MUST be part of the key -- otherwise two symbols' first trades would
    // collide and the second would be dropped as a false "replay".
    static std::string dedupe_key(const Symbol& symbol, std::uint64_t fill_seq, exchange::Side side) {
        return symbol + '|' + std::to_string(fill_seq) + (side == exchange::Side::Sell ? "|S" : "|B");
    }

    // Charge the transaction fee (both sides) + the house's IPO-proceeds
    // diversion for one just-applied fill. Requires mutex_ held; mutates `cash`
    // (the filling account's, already trade-adjusted by the caller) and pool_,
    // persisting both. A no-op when economy_ is all-zero.
    void apply_fee_and_diversion_locked(const AccountFill& fill, Cents proceeds, Cents& cash);

    PersistentStore& store_;
    EconomyConfig economy_;
    DividendPool pool_;
    mutable std::mutex mutex_;

    std::unordered_map<AccountId, Cents> cash_;
    std::unordered_map<AccountId, std::unordered_map<Symbol, Shares>> positions_;
    std::unordered_map<AccountId, std::unordered_map<Symbol, Shares>> reserved_;
    std::unordered_map<Symbol, Shares> issuance_;
    std::unordered_set<std::string> processed_;
};

}  // namespace exchange::custody
