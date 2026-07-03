#pragma once

#include <mutex>
#include <unordered_map>

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

namespace exchange::server::app {

// The in-process underwriter/house. At listing it issues a club's
// entire share inventory to the HOUSE account and rests a sell for all of it at
// the opening price -- so a broker's first purchase is literally buying from
// seeded IPO inventory. It is a well-behaved client of the SAME OrderRouter and
// OutboundSink as browsers: it registers as its own session and, crucially,
// attributes the HOUSE side of every fill into the ledger, so the standing
// integrity invariant (issued == house remaining + Σ broker holdings) is a real
// cross-check rather than a tautology.
//
// Its delivery callback fires on a SymbolEngineActor worker thread (like any
// sink subscriber), so its order->symbol map is mutex-guarded.
class HouseClient {
public:
    HouseClient(OrderRouter& router, OutboundSink& sink, custody::CustodyLedger& ledger,
                SessionId house_session);

    // Issue `total_shares` of `symbol` to the house and rest a sell for all of
    // it at `opening_price`. Called once per club at season start.
    void list(const custody::Symbol& symbol, custody::Shares total_shares, exchange::Price opening_price);

    // Stabilization-window control: cancel the current resting ask and re-post
    // the house's whole remaining inventory at `new_price` (the underwriter's
    // declining offer schedule). No-op if the house holds nothing.
    void reprice(const custody::Symbol& symbol, exchange::Price new_price);

    // Window close: cancel the current resting ask and DO NOT re-post. The
    // remaining inventory stays inert in the house account -- treasury,
    // withdrawn from the book and excluded from float for the rest of the
    // season. Returns the treasury quantity so callers can record it.
    custody::Shares retire(const custody::Symbol& symbol);

private:
    void deliver(OutboundEvent event);
    // Cancel the house's current resting order for `symbol`, if any (requires
    // mutex_ held). Leaves symbol_by_order_/order_by_symbol_ consistent.
    void cancel_current(const custody::Symbol& symbol);

    OrderRouter& router_;
    OutboundSink& sink_;
    custody::CustodyLedger& ledger_;
    SessionId session_;

    std::mutex mutex_;
    std::unordered_map<exchange::OrderId, custody::Symbol> symbol_by_order_;
    std::unordered_map<custody::Symbol, exchange::OrderId> order_by_symbol_;
};

}  // namespace exchange::server::app
