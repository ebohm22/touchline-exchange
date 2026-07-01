#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exchange/order_request.hpp"
#include "exchange/server/order_id_allocator.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/server/symbol_engine_actor.hpp"
#include "exchange/types.hpp"

namespace exchange::server {

// The set of tradeable symbols, read from config at startup -- never
// hardcoded in the router/actor code. Plain data -- no file/JSON I/O
// happens here; that's symbol_registry's loader.
struct SymbolRegistry {
    std::vector<std::string> symbols;
};

enum class RouteResult : std::uint8_t { Routed, UnknownSymbol };

// The only thing that may dispatch to a SymbolEngineActor -- no exceptions
// to routing through this class. Owns the single global OrderIdAllocator so
// ids are unique across every symbol.
class OrderRouter {
public:
    OrderRouter(SymbolRegistry registry, OutboundSink& sink);

    // Assigns the global id (only for a known symbol -- an unknown-symbol
    // route consumes no id) and dispatches.
    std::pair<RouteResult, exchange::OrderId> route_new_order(const std::string& symbol,
                                                                exchange::OrderRequest req,
                                                                SessionId session);

    RouteResult route_cancel(const std::string& symbol, exchange::OrderId router_id);

    // Shuts down every actor, in registry order.
    void shutdown_all();

private:
    std::vector<std::string> registry_order_;
    OutboundSink& sink_;
    OrderIdAllocator id_allocator_;
    std::unordered_map<std::string, std::unique_ptr<SymbolEngineActor>> actors_;
};

}  // namespace exchange::server
