#include "exchange/server/order_router.hpp"

#include <utility>

namespace exchange::server {

OrderRouter::OrderRouter(SymbolRegistry registry, OutboundSink& sink)
    : registry_order_(std::move(registry.symbols)), sink_(sink) {
    for (const auto& symbol : registry_order_) {
        actors_.emplace(symbol, std::make_unique<SymbolEngineActor>(symbol, sink_));
    }
}

std::pair<RouteResult, exchange::OrderId> OrderRouter::route_new_order(const std::string& symbol,
                                                                        exchange::OrderRequest req,
                                                                        SessionId session) {
    auto it = actors_.find(symbol);
    if (it == actors_.end()) {
        return {RouteResult::UnknownSymbol, exchange::NO_ORDER_ID};
    }

    exchange::OrderId router_id = id_allocator_.next();
    sink_.register_order_owner(router_id, session);
    it->second->submit(router_id, req);
    return {RouteResult::Routed, router_id};
}

RouteResult OrderRouter::route_cancel(const std::string& symbol, exchange::OrderId router_id) {
    auto it = actors_.find(symbol);
    if (it == actors_.end()) {
        return RouteResult::UnknownSymbol;
    }
    it->second->cancel(router_id);
    return RouteResult::Routed;
}

void OrderRouter::shutdown_all() {
    for (const auto& symbol : registry_order_) {
        auto it = actors_.find(symbol);
        if (it != actors_.end()) it->second->request_shutdown();
    }
}

}  // namespace exchange::server
