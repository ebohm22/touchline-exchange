#pragma once

#include <cstdint>
#include <string>
#include <thread>
#include <unordered_map>
#include <variant>

#include "exchange/matching_engine.hpp"
#include "exchange/order_request.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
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
    SymbolEngineActor(std::string symbol, OutboundSink& sink, marketdata::MarketDataPublisher& market_data);
    ~SymbolEngineActor();

    SymbolEngineActor(SymbolEngineActor&&) = delete;
    SymbolEngineActor(const SymbolEngineActor&) = delete;
    SymbolEngineActor& operator=(SymbolEngineActor&&) = delete;
    SymbolEngineActor& operator=(const SymbolEngineActor&) = delete;

    // Thread-safe: callable concurrently from any number of threads.
    void submit(exchange::OrderId router_id, exchange::OrderRequest req);
    void cancel(exchange::OrderId router_id);

    // Thread-safe. Queued through the same FIFO queue as submit()/cancel(),
    // so the snapshot-then-join-the-live-list step this triggers is atomic
    // with respect to any concurrent submit/cancel: nothing can be processed
    // between "read the current book" and "start receiving live updates."
    void subscribe(SessionId session, marketdata::MarketDataDeliverFn deliver, std::size_t depth);

    // Also queued (not applied immediately) so a subscribe immediately
    // followed by an unsubscribe for the same session -- e.g. a client that
    // doesn't wait for the snapshot before unsubscribing -- can never have
    // the unsubscribe "lose" a race against a not-yet-processed subscribe.
    // Both are processed strictly in the order they were called.
    void unsubscribe(SessionId session);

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
    struct SubscribeMsg {
        SessionId session;
        marketdata::MarketDataDeliverFn deliver;
        std::size_t depth;
    };
    struct UnsubscribeMsg {
        SessionId session;
    };
    using ActorMessage = std::variant<SubmitMsg, CancelMsg, SubscribeMsg, UnsubscribeMsg>;

    // Tracks a currently-resting order's remaining quantity, sourced purely
    // from data this class already receives (SubmitResult.resting_qty and
    // each Fill's trade_qty) -- there is no other signal for "this resting
    // order just got fully depleted." side/price identify which book level
    // to re-publish when this order is depleted or cancelled.
    struct RestingEntry {
        exchange::OrderId router_id;
        exchange::Qty remaining_qty;
        exchange::Side side;
        exchange::Price price;
    };

    void run();
    void handle_submit(const SubmitMsg& msg);
    void handle_cancel(const CancelMsg& msg);
    void handle_subscribe(const SubscribeMsg& msg);
    void handle_unsubscribe(const UnsubscribeMsg& msg);
    void apply_fill(const exchange::Fill& fill, exchange::OrderId incoming_router_id);

    // Market-data emission. Re-derives the current level quantity via
    // get_book_snapshot() rather than hand-diffing before/after state --
    // simple and correct at this scale, and needs no MatchingEngine changes.
    std::uint64_t next_market_sequence();
    exchange::Qty level_qty_at(exchange::Side side, exchange::Price price);
    void publish_trade(exchange::Price price, exchange::Qty qty);
    void publish_book_update(exchange::Side side, exchange::Price price);

    std::string symbol_;
    OutboundSink& sink_;
    marketdata::MarketDataPublisher& market_data_;
    exchange::MatchingEngine engine_;
    ThreadSafeQueue<ActorMessage> queue_;
    std::unordered_map<exchange::OrderId, exchange::OrderId> engine_id_by_router_id_;
    std::unordered_map<exchange::OrderId, RestingEntry> resting_by_engine_id_;
    std::uint64_t market_sequence_ = 0;
    std::thread worker_;
    bool shutdown_requested_ = false;
};

}  // namespace exchange::server
