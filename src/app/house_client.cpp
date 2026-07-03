#include "exchange/app/house_client.hpp"

#include <utility>
#include <variant>

#include "exchange/order_request.hpp"
#include "exchange/server/orderentry/account_attribution.hpp"

namespace exchange::server::app {

HouseClient::HouseClient(OrderRouter& router, OutboundSink& sink, custody::CustodyLedger& ledger,
                         SessionId house_session)
    : router_(router), sink_(sink), ledger_(ledger), session_(house_session) {
    // Register as the house session so the sink routes fills of the house's
    // orders here. The callback runs on an actor thread; deliver() is thread-safe.
    sink_.connect_session(session_, [this](OutboundEvent event) { deliver(std::move(event)); });
}

void HouseClient::list(const custody::Symbol& symbol, custody::Shares total_shares,
                       exchange::Price opening_price) {
    // Idempotent across a restart: issue the shares only the first time this
    // symbol is listed (issuance is persisted). On a mid-season restart the
    // engine's book is gone but the ledger's positions survive, so we re-place a
    // sell for whatever inventory the house STILL holds -- restoring IPO
    // liquidity without double-issuing.
    if (ledger_.issued(symbol) == 0) {
        // Genesis of the symbol's shares: credited to the house WITHOUT moving
        // cash, recorded as issuance so the integrity invariant has a total.
        ledger_.issue_shares(custody::HOUSE_ACCOUNT, symbol, total_shares);
    }

    const custody::Shares remaining = ledger_.position(custody::HOUSE_ACCOUNT, symbol);
    if (remaining <= 0) return;  // house sold out -- nothing to rest

    exchange::OrderRequest req{exchange::Side::Sell, exchange::OrderType::Limit, opening_price,
                               static_cast<exchange::Qty>(remaining)};
    auto [result, order_id] = router_.route_new_order(symbol, req, session_);
    if (result != RouteResult::Routed) return;  // unknown symbol -- nothing rested
    std::lock_guard<std::mutex> lock(mutex_);
    symbol_by_order_[order_id] = symbol;
    order_by_symbol_[symbol] = order_id;
}

void HouseClient::cancel_current(const custody::Symbol& symbol) {
    auto it = order_by_symbol_.find(symbol);
    if (it == order_by_symbol_.end()) return;
    const exchange::OrderId order_id = it->second;
    router_.route_cancel(symbol, order_id);
    symbol_by_order_.erase(order_id);
    order_by_symbol_.erase(it);
}

void HouseClient::reprice(const custody::Symbol& symbol, exchange::Price new_price) {
    std::lock_guard<std::mutex> lock(mutex_);
    cancel_current(symbol);
    const custody::Shares remaining = ledger_.position(custody::HOUSE_ACCOUNT, symbol);
    if (remaining <= 0) return;  // sold out -- nothing to re-rest
    exchange::OrderRequest req{exchange::Side::Sell, exchange::OrderType::Limit, new_price,
                               static_cast<exchange::Qty>(remaining)};
    auto [result, order_id] = router_.route_new_order(symbol, req, session_);
    if (result != RouteResult::Routed) return;
    symbol_by_order_[order_id] = symbol;
    order_by_symbol_[symbol] = order_id;
}

custody::Shares HouseClient::retire(const custody::Symbol& symbol) {
    std::lock_guard<std::mutex> lock(mutex_);
    cancel_current(symbol);
    return ledger_.position(custody::HOUSE_ACCOUNT, symbol);  // inert treasury remainder
}

void HouseClient::deliver(OutboundEvent event) {
    // The house only rests sells, so any fill it receives is a SELL of its
    // inventory. Attribute the house side into the ledger (cash up, shares down);
    // ignore acks and rejects.
    auto* fill = std::get_if<OutboundFill>(&event);
    if (fill == nullptr) return;

    custody::Symbol symbol;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = symbol_by_order_.find(fill->order_id);
        if (it == symbol_by_order_.end()) return;
        symbol = it->second;
    }
    orderentry::attribute_fill(ledger_, custody::HOUSE_ACCOUNT, symbol, exchange::Side::Sell, *fill);
}

}  // namespace exchange::server::app
