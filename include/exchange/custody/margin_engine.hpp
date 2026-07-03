#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"

namespace exchange::custody {

// An account's aggregate short exposure, marked to market right now:
// short_liability = Σ over short positions of |qty| x current price;
// equity = the account's net worth (cash + Σ qty x price over ALL positions --
// a short's negative qty already makes its own contribution negative, so this
// is exactly net_worth().total, no separate formula needed); breached = true
// once equity has fallen below maintenance_ratio x short_liability.
struct MarginState {
    Cents equity = 0;
    Cents short_liability = 0;
    bool  breached = false;
};

// Continuously marks every account's short exposure to market and detects
// maintenance breaches. Re-marking is SYNCHRONOUS and event-driven from three
// call sites (a position change, a price tick on a symbol some account is
// short, a dividend payout) -- never scheduler-tick polling, which would tie
// margin-call timing to tick granularity and do wasted work recomputing
// accounts nothing happened to. `now_s` is the caller's own simulated-clock
// reading (never wall-clock), used only to time an optional grace window.
//
// Concurrency: mutex-guarded, same discipline as CustodyLedger -- touched
// from multiple SymbolEngineActor/gateway-strand threads (a price tick on one
// actor thread, a fill on another).
class MarginEngine {
public:
    MarginEngine(CustodyLedger& ledger, const PriceOracle& prices, MarginConfig cfg);

    // A position just changed for (account, symbol) -- called right after the
    // ledger mutation, same thread. Updates the reverse (symbol -> shorting
    // accounts) index and re-checks this account.
    void on_position_changed(AccountId account, const Symbol& symbol, std::int64_t now_s = 0);

    // `symbol` just traded at `price` -- re-marks only the accounts already
    // known to hold a short in this symbol (the reverse index), never a full
    // account scan.
    void on_price_update(const Symbol& symbol, exchange::Price price, std::int64_t now_s = 0);

    // A dividend payout just ran for `gameweek`; re-check every account that
    // was debited as a short holder (a debit can itself push equity into
    // breach -- the payout amount already landed in the ledger by the time
    // this is called).
    void on_dividend_paid(std::uint32_t gameweek, const std::vector<AccountId>& affected_accounts,
                          std::int64_t now_s = 0);

    // Fresh computation (not cached) of one account's current margin state.
    MarginState state(AccountId account) const;

    // Fired the FIRST time an account crosses into breach (latched: does not
    // re-fire every subsequent tick while still breached), after any
    // configured grace window has elapsed. Cleared automatically once the
    // account's state is no longer breached.
    void set_breach_handler(std::function<void(AccountId, const Symbol&, MarginState)> handler);

    // Every account this engine currently tracks as holding a short in ANY
    // symbol (union of the reverse index) -- used by margin_consistency_check
    // and by tests, not a general-purpose account listing.
    std::vector<AccountId> tracked_short_accounts() const;

    // The insolvency floor: set by the LiquidationExecutor once
    // forced liquidation completes and equity is still negative. The gateway
    // consults is_insolvent before accepting any new order from the account --
    // a defined terminal state, not an undefined one. There is no path back;
    // an insolvent account stays insolvent for the rest of the run.
    void mark_insolvent(AccountId account);
    bool is_insolvent(AccountId account) const;

private:
    MarginState compute_state_locked(AccountId account) const;
    void recheck_locked(AccountId account, const Symbol& symbol, std::int64_t now_s,
                        std::vector<std::tuple<AccountId, Symbol, MarginState>>& to_fire);

    mutable std::mutex mutex_;
    CustodyLedger& ledger_;
    const PriceOracle& prices_;
    MarginConfig cfg_;

    // Ordered (std::set), not unordered_set: a price tick iterates this to
    // decide which accounts to recheck / fire breach events for, and that is
    // a decision path -- per this project's determinism rule, never iterate
    // an unordered container there (a season replay must reproduce byte for
    // byte, including breach-event ordering when multiple accounts breach on
    // the same tick).
    std::unordered_map<Symbol, std::set<AccountId>> shorts_by_symbol_;
    std::unordered_set<AccountId> breached_;                 // latched: already fired, unresolved (membership test only, never iterated)
    std::unordered_map<AccountId, std::int64_t> breach_deadline_;  // grace-window expiry, if pending (membership/lookup only)
    std::unordered_set<AccountId> insolvent_;                // terminal; membership test only, never iterated
    std::function<void(AccountId, const Symbol&, MarginState)> breach_handler_;
};

// Companion to CustodyLedger::integrity_check (the margin extension):
// asserts the engine's own bookkeeping agrees with a raw ledger scan -- every
// account the ledger shows holding a short position in some symbol must be
// one the engine is tracking (via its reverse index), and their aggregate
// short_liability must match to the cent. A free function (not a
// CustodyLedger method) so custody_ledger.hpp never has to depend on
// margin_engine.hpp.
bool margin_consistency_check(const CustodyLedger& ledger, const MarginEngine& engine,
                              const PriceOracle& prices);

// A headroom ESTIMATE: how many MORE shares of `symbol` this account could
// sell (going further short, beyond however much it already holds/is short)
// right now without breaching initial margin OR the aggregate short-interest
// cap -- the same two gates CustodyLedger::try_reserve_sell checks, exposed as
// a pure, reusable function so bot shells and the market maker's
// RiskManager can size their own orders to avoid spamming rejected
// orders, rather than each re-deriving (and risking drifting from) the
// ledger's formula. This is an ESTIMATE for sizing, not authoritative -- the
// gateway's try_reserve_sell remains the one real, atomic gate; a client can
// still be rejected if account/market state moved between this estimate and
// the actual order (e.g. another account's concurrent short ate the
// remaining cap headroom).
Shares max_additional_short(const CustodyLedger& ledger, const PriceOracle& prices, AccountId account,
                            const Symbol& symbol, const MarginConfig& cfg);

}  // namespace exchange::custody
