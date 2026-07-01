#pragma once

#include <string>
#include <thread>
#include <unordered_map>
#include <variant>

#include "exchange/matching_engine.hpp"
#include "exchange/order_request.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/server/thread_safe_queue.hpp"
#include "exchange/types.hpp"

namespace exchange::server {

// One instance per symbol. Owns exactly one MatchingEngine and one dedicated
// std::thread. submit()/cancel() are the ONLY thread-safe entry points --
// callable from any connection-handler thread. Every order id passed in and
// handed back out is a *router* id (globally unique, allocated by
// OrderRouter before dispatch); this class is the one place that reconciles
// it with MatchingEngine's own per-engine monotonic id (see the translation
// maps below).
class SymbolEngineActor {
public:
    SymbolEngineActor(std::string symbol, OutboundSink& sink);
    ~SymbolEngineActor();

    SymbolEngineActor(SymbolEngineActor&&) = delete;
    SymbolEngineActor(const SymbolEngineActor&) = delete;
    SymbolEngineActor& operator=(SymbolEngineActor&&) = delete;
    SymbolEngineActor& operator=(const SymbolEngineActor&) = delete;

    // Thread-safe: callable concurrently from any number of threads.
    void submit(exchange::OrderId router_id, exchange::OrderRequest req);
    void cancel(exchange::OrderId router_id);

    // Pushes a poison pill and joins the worker thread. Idempotent -- safe to
    // call more than once, and safe to omit (the destructor calls it too).
    void request_shutdown();

    const std::string& symbol() const { return symbol_; }

private:
    struct SubmitMsg {
        exchange::OrderId router_id;
        exchange::OrderRequest req;
    };
    struct CancelMsg {
        exchange::OrderId router_id;
    };
    using ActorMessage = std::variant<SubmitMsg, CancelMsg>;

    // Tracks a currently-resting order's remaining quantity, sourced purely
    // from data this class already receives (SubmitResult.resting_qty and
    // each Fill's trade_qty) -- there is no other signal for "this resting
    // order just got fully depleted."
    struct RestingEntry {
        exchange::OrderId router_id;
        exchange::Qty remaining_qty;
    };

    void run();
    void handle_submit(const SubmitMsg& msg);
    void handle_cancel(const CancelMsg& msg);
    void apply_fill(const exchange::Fill& fill, exchange::OrderId incoming_router_id);

    std::string symbol_;
    OutboundSink& sink_;
    exchange::MatchingEngine engine_;
    ThreadSafeQueue<ActorMessage> queue_;
    std::unordered_map<exchange::OrderId, exchange::OrderId> engine_id_by_router_id_;
    std::unordered_map<exchange::OrderId, RestingEntry> resting_by_engine_id_;
    std::thread worker_;
    bool shutdown_requested_ = false;
};

}  // namespace exchange::server
