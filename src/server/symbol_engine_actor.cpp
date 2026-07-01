#include "exchange/server/symbol_engine_actor.hpp"

#include <utility>

#include "exchange/server/log.hpp"

namespace exchange::server {

namespace {
// Past this many queued-but-unprocessed messages, submit() logs a warning.
// The queue itself stays unbounded -- no hard cap or rejection.
constexpr std::size_t kQueueBackpressureWarningThreshold = 10'000;
}  // namespace

SymbolEngineActor::SymbolEngineActor(std::string symbol, OutboundSink& sink)
    : symbol_(std::move(symbol)), sink_(sink), engine_(), worker_([this] { run(); }) {}

SymbolEngineActor::~SymbolEngineActor() { request_shutdown(); }

void SymbolEngineActor::submit(exchange::OrderId router_id, exchange::OrderRequest req) {
    log_event("received", router_id, symbol_);
    queue_.push(ActorMessage{SubmitMsg{router_id, req}});
    std::size_t pending = queue_.size();
    if (pending > kQueueBackpressureWarningThreshold) {
        log_event("backpressure_warning", router_id, symbol_ + " queue depth=" + std::to_string(pending));
    }
}

void SymbolEngineActor::cancel(exchange::OrderId router_id) {
    queue_.push(ActorMessage{CancelMsg{router_id}});
}

void SymbolEngineActor::request_shutdown() {
    if (shutdown_requested_) return;
    shutdown_requested_ = true;
    queue_.shutdown();
    if (worker_.joinable()) worker_.join();
}

void SymbolEngineActor::run() {
    while (auto msg = queue_.pop()) {
        std::visit(
            [this](auto&& m) {
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, SubmitMsg>) {
                    handle_submit(m);
                } else {
                    handle_cancel(m);
                }
            },
            *msg);
    }
}

void SymbolEngineActor::handle_submit(const SubmitMsg& msg) {
    exchange::SubmitResult result = engine_.submit_order(msg.req);

    if (result.status == exchange::OrderStatus::Rejected) {
        log_event("rejected", msg.router_id, symbol_);
        sink_.publish_for_order(msg.router_id, OutboundReject{result.reject_reason});
        return;
    }

    log_event("acked", msg.router_id, symbol_);
    sink_.publish_for_order(msg.router_id, OutboundAck{msg.router_id});

    for (const auto& fill : result.fills) {
        log_event("filled", msg.router_id, symbol_ + " qty=" + std::to_string(fill.trade_qty));
        apply_fill(fill, msg.router_id);
    }

    if (result.resting_qty > 0) {
        engine_id_by_router_id_[msg.router_id] = result.id;
        resting_by_engine_id_[result.id] = RestingEntry{msg.router_id, result.resting_qty};
    }
}

void SymbolEngineActor::apply_fill(const exchange::Fill& fill, exchange::OrderId incoming_router_id) {
    auto it = resting_by_engine_id_.find(fill.resting_order_id);
    exchange::OrderId resting_router_id = exchange::NO_ORDER_ID;
    bool fully_depleted = false;
    if (it != resting_by_engine_id_.end()) {
        resting_router_id = it->second.router_id;
        it->second.remaining_qty -= fill.trade_qty;
        fully_depleted = it->second.remaining_qty <= 0;
    }

    if (resting_router_id != exchange::NO_ORDER_ID) {
        sink_.publish_for_order(
            resting_router_id,
            OutboundFill{resting_router_id, incoming_router_id, fill.trade_price, fill.trade_qty});
    }
    sink_.publish_for_order(
        incoming_router_id,
        OutboundFill{incoming_router_id, resting_router_id, fill.trade_price, fill.trade_qty});

    if (fully_depleted) {
        resting_by_engine_id_.erase(fill.resting_order_id);
        engine_id_by_router_id_.erase(resting_router_id);
        sink_.forget_order(resting_router_id);
    }
}

void SymbolEngineActor::handle_cancel(const CancelMsg& msg) {
    auto it = engine_id_by_router_id_.find(msg.router_id);
    if (it == engine_id_by_router_id_.end()) return;

    exchange::OrderId engine_id = it->second;
    if (engine_.cancel_order(engine_id)) {
        resting_by_engine_id_.erase(engine_id);
        engine_id_by_router_id_.erase(it);
        sink_.forget_order(msg.router_id);
    }
}

}  // namespace exchange::server
