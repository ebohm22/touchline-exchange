#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

namespace exchange::custody {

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
    explicit CustodyLedger(PersistentStore& store);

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
    // relegation cash-out (credit cash, zero the position at the final price) and
    // by the dividend engine (credit cash). Not idempotent; callers guard.
    void credit_cash(AccountId account, Cents amount);
    void set_position_to_zero(AccountId account, const Symbol& symbol);

    // --- reservations (short-sell prevention) ---
    // Atomically check-and-reserve `qty` shares for a pending sell. Returns false
    // (reserving nothing) if available = position - already-reserved < qty. This
    // closes the check-then-fill race between concurrent sells of one account.
    bool try_reserve_shares(AccountId account, const Symbol& symbol, Shares qty);
    void release_reservation(AccountId account, const Symbol& symbol, Shares qty);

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
    // The globally-unique dedupe key for one applied fill. fill_seq is only unique
    // within a symbol's engine (each MatchingEngine has its own sequence), so the
    // symbol MUST be part of the key -- otherwise two symbols' first trades would
    // collide and the second would be dropped as a false "replay".
    static std::string dedupe_key(const Symbol& symbol, std::uint64_t fill_seq, exchange::Side side) {
        return symbol + '|' + std::to_string(fill_seq) + (side == exchange::Side::Sell ? "|S" : "|B");
    }

    PersistentStore& store_;
    mutable std::mutex mutex_;

    std::unordered_map<AccountId, Cents> cash_;
    std::unordered_map<AccountId, std::unordered_map<Symbol, Shares>> positions_;
    std::unordered_map<AccountId, std::unordered_map<Symbol, Shares>> reserved_;
    std::unordered_map<Symbol, Shares> issuance_;
    std::unordered_set<std::string> processed_;
};

}  // namespace exchange::custody
