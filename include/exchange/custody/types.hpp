#pragma once

#include <cassert>
#include <cstdint>
#include <string>

#include "exchange/types.hpp"

// Phase 6 application-layer value types: broker accounts, share custody, and the
// account-attributed projection of a fill. Same discipline as the engine's
// Price/Qty (see exchange/types.hpp): MONEY IS AN INTEGER COUNT OF CENTS, never a
// float -- accumulated rounding across many trades and dividend payouts is the
// same class of bug here as it was in the match loop.

namespace exchange::custody {

using AccountId = std::uint64_t;  // registry-assigned; 0 == NO_ACCOUNT
using Symbol    = std::string;    // matches the server-layer symbol identity

// 1 tick == 1 cent, so an engine Price is directly a Cents amount and
// price * qty is an exact integer notional. Both signed so an overdraft / a
// negative share count is a *detectable* value, not a wrapped huge unsigned.
using Cents  = std::int64_t;
using Shares = std::int64_t;

inline constexpr AccountId NO_ACCOUNT = 0;
// The underwriter/house account. Reserved, well-known id: it holds each symbol's
// initial issued inventory and is the counterparty to every IPO purchase. It is
// deliberately NOT a broker (excluded from the registry and the leaderboard).
inline constexpr AccountId HOUSE_ACCOUNT = 1;
// The single privileged actor allowed to submit orders "on behalf
// of" a breached account for forced liquidation (see the gateway's
// on_behalf_of handling). Reserved and well-known like HOUSE_ACCOUNT -- not a
// broker, excluded from the registry's normal signup counter and the
// leaderboard, and never itself the counterparty of a trade (every fill it
// causes is attributed to the account it is liquidating, never to itself).
inline constexpr AccountId LIQUIDATOR_ACCOUNT = 2;

// Identity of a broker. Current cash lives in the CustodyLedger, not here;
// starting_cash is recorded for audit / the welcome message.
struct Account {
    AccountId   id;
    std::string broker_name;
    Cents       starting_cash;

    friend bool operator==(const Account&, const Account&) = default;
};

struct Position {
    AccountId account;
    Symbol    symbol;
    Shares    qty;

    friend bool operator==(const Position&, const Position&) = default;
};

// cash + Σ(shares × last_trade_price). Split out so callers can show the pieces.
struct NetWorth {
    Cents cash;
    Cents holdings_value;
    Cents total;

    friend bool operator==(const NetWorth&, const NetWorth&) = default;
};

// The account-layer projection of one OutboundFill. Built by attribute_fill()
// (see custody/attribution.hpp) at the gateway / house delivery point, which is
// the only place that knows both the owning account AND the order's symbol/side.
// fill_seq is the engine-global monotonic fill sequence; (fill_seq, side) is the
// idempotency key -- NOT order_id, which repeats across an order's partial fills.
struct AccountFill {
    AccountId       account;
    Symbol          symbol;
    exchange::Side  side;
    exchange::Price price;
    exchange::Qty   qty;
    exchange::OrderId order_id;  // the recipient's own order (for the portfolio echo)
    std::uint64_t   fill_seq;

    friend bool operator==(const AccountFill&, const AccountFill&) = default;
};

// An immutable record-date holding, captured at the gameweek lock. Payout reads
// these rows, never the live position table, so a broker who sells after lock
// still receives the dividend they were entitled to at lock time.
struct PositionSnapshot {
    std::uint32_t gameweek;
    AccountId     account;
    Symbol        symbol;
    Shares        qty;

    friend bool operator==(const PositionSnapshot&, const PositionSnapshot&) = default;
};

// Overflow-checked integer notional. Inputs are engine-validated (<= MAX_PRICE/MAX_QTY),
// so this never overflows in practice; the guard asserts rather than wrapping if
// that ever changes.
inline Cents notional_cents(exchange::Price price, std::int64_t qty) {
    Cents result = 0;
    const bool overflow = __builtin_mul_overflow(static_cast<Cents>(price), static_cast<Cents>(qty), &result);
    assert(!overflow && "custody notional overflow");
    (void)overflow;
    return result;
}

// bps (basis points, 1/10000) of a NON-NEGATIVE cents amount, floored, computed
// in 128 bits so a large notional * bps never overflows int64. The single
// implementation of the transaction-fee / IPO-diversion rate math,
// shared by the CustodyLedger (which charges it) and the season harness (which
// must record the identical amount for the observer projections to reconcile).
// Returns 0 for a zero/negative rate or a zero amount.
inline Cents bps_amount(Cents amount, std::int64_t bps) {
    if (bps <= 0 || amount <= 0) return 0;
    const __int128 product = static_cast<__int128>(amount) * static_cast<__int128>(bps);
    return static_cast<Cents>(product / 10'000);
}

}  // namespace exchange::custody
