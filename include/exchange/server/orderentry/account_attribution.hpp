#pragma once

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

// The shared fill-attribution helper (Phase 6, decision "attribution at each
// session->account delivery point via a shared helper, never the sink"). It is
// the ONE place that turns a transport-neutral OutboundFill into an
// account-attributed AccountFill -- called by the browser gateway connection and
// by the in-process house client, each supplying the account + the order's
// symbol/side it privately knows. Header-only and Boost-free: it depends only on
// the server_core OutboundFill struct and the custody types, so it links into
// both the gateway (server_orderentry) and the house (server_app), and its unit
// tests run in the fast dependency-light executable.
namespace exchange::server::orderentry {

// Build the account-layer projection of one delivered fill. symbol/side come
// from the caller's private per-order map; price/qty/order_id/fill_seq from the
// OutboundFill. (fill_seq, side) is the ledger's idempotency key.
inline custody::AccountFill make_account_fill(custody::AccountId account, const custody::Symbol& symbol,
                                              exchange::Side side, const OutboundFill& fill) {
    return custody::AccountFill{account, symbol,       side,         fill.price,
                               fill.qty, fill.order_id, fill.fill_seq};
}

// Attribute one delivered fill into the ledger. Idempotent (the ledger dedupes
// on (fill_seq, side)), so a replay or a redelivery is harmless.
inline void attribute_fill(custody::CustodyLedger& ledger, custody::AccountId account,
                           const custody::Symbol& symbol, exchange::Side side, const OutboundFill& fill) {
    ledger.apply_account_fill(make_account_fill(account, symbol, side, fill));
}

}  // namespace exchange::server::orderentry
