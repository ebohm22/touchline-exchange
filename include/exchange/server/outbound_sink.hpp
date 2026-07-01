#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <variant>

#include "exchange/order_request.hpp"
#include "exchange/types.hpp"

namespace exchange::server {

// Opaque handle identifying a connected client session (one per TCP
// connection -- see ConnectionHandler).
using SessionId = std::uint64_t;

// Server-side event shapes pushed OUT to clients. Kept separate from
// protocol/wire_types.hpp so this header stays JSON-free. Fields are always
// relative to the *recipient*: order_id is always "your own order's id",
// never the raw engine-internal id.
struct OutboundAck {
    exchange::OrderId order_id;

    friend bool operator==(const OutboundAck&, const OutboundAck&) = default;
};
struct OutboundFill {
    exchange::OrderId order_id;         // the recipient's own order
    exchange::OrderId counterparty_id;  // the other side's order
    exchange::Price price;
    exchange::Qty qty;
    // The engine-global monotonic fill sequence for this match (== Fill.sequence,
    // the same value the public feed exposes on TradeEvent). Account-NEUTRAL: it
    // is a public property of the trade, not account data, so carrying it here
    // does not breach the "sink/actor stay account-free" rule. The Phase 6
    // custody layer needs it to form a per-fill idempotency key -- (fill_seq,
    // side) -- because order_id repeats across an order's partial fills.
    std::uint64_t fill_seq = 0;

    friend bool operator==(const OutboundFill&, const OutboundFill&) = default;
};
struct OutboundReject {
    exchange::RejectReason reason;
    // The rejected order's id. The sink already routes a reject to its owning
    // session by order id; carrying it here (account-NEUTRAL) lets the gateway
    // both re-tag the reject with the submitter's client_tag and release any
    // shares it reserved for that order. NO_ORDER_ID for rejects not tied to a
    // routed order (e.g. a malformed frame the gateway rejects before routing).
    exchange::OrderId order_id = exchange::NO_ORDER_ID;

    friend bool operator==(const OutboundReject&, const OutboundReject&) = default;
};

using OutboundEvent = std::variant<OutboundAck, OutboundFill, OutboundReject>;

using DeliverFn = std::function<void(OutboundEvent)>;

// The single mechanism for "push an event to whoever cares about this
// order." Today there's exactly one subscriber per order (the submitter);
// a future market-data fan-out could extend the *implementation's* internal
// resolution to a symbol-level subscriber list without SymbolEngineActor's
// calling convention (always publish_for_order(order_id, event)) ever
// changing.
class OutboundSink {
public:
    virtual ~OutboundSink() = default;

    // Called by OrderRouter at submit time (it knows the submitting
    // session), before the actor could possibly emit an event for this order.
    virtual void register_order_owner(exchange::OrderId order_id, SessionId owner) = 0;

    // Called once the order reaches a terminal state (fully filled or
    // cancelled) to stop tracking it.
    virtual void forget_order(exchange::OrderId order_id) = 0;

    // Called from a SymbolEngineActor's own worker thread. Must be
    // thread-safe: many actor threads may call this concurrently on the same
    // sink. A publish for an unregistered/already-forgotten order id is
    // silently dropped -- the order is terminal and nobody is listening
    // anymore, this is not an error.
    virtual void publish_for_order(exchange::OrderId order_id, OutboundEvent event) = 0;

    virtual void connect_session(SessionId id, DeliverFn deliver) = 0;
    virtual void disconnect_session(SessionId id) = 0;
};

// Concrete in-memory implementation: a session registry + an order-owner map,
// both guarded by one mutex. Used directly as the server's sink (wired to
// real socket delivery by ConnectionHandler) and as its own test double.
class RecordingOutboundSink : public OutboundSink {
public:
    void register_order_owner(exchange::OrderId order_id, SessionId owner) override {
        std::lock_guard<std::mutex> lock(mutex_);
        order_owner_[order_id] = owner;
    }

    void forget_order(exchange::OrderId order_id) override {
        std::lock_guard<std::mutex> lock(mutex_);
        order_owner_.erase(order_id);
    }

    void publish_for_order(exchange::OrderId order_id, OutboundEvent event) override {
        DeliverFn deliver;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto owner_it = order_owner_.find(order_id);
            if (owner_it == order_owner_.end()) return;
            auto session_it = sessions_.find(owner_it->second);
            if (session_it == sessions_.end()) return;
            deliver = session_it->second;
        }
        deliver(std::move(event));
    }

    void connect_session(SessionId id, DeliverFn deliver) override {
        std::lock_guard<std::mutex> lock(mutex_);
        sessions_[id] = std::move(deliver);
    }

    void disconnect_session(SessionId id) override {
        std::lock_guard<std::mutex> lock(mutex_);
        sessions_.erase(id);
    }

private:
    std::mutex mutex_;
    std::unordered_map<SessionId, DeliverFn> sessions_;
    std::unordered_map<exchange::OrderId, SessionId> order_owner_;
};

}  // namespace exchange::server
