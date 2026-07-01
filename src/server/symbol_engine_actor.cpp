#include "exchange/server/symbol_engine_actor.hpp"

#include <set>
#include <utility>

#include "exchange/server/log.hpp"

namespace exchange::server {

namespace {
// Past this many queued-but-unprocessed messages, submit() logs a warning.
// The queue itself stays unbounded -- no hard cap or rejection.
constexpr std::size_t kQueueBackpressureWarningThreshold = 10'000;
}  // namespace

SymbolEngineActor::SymbolEngineActor(std::string symbol, OutboundSink& sink,
                                      marketdata::MarketDataPublisher& market_data)
    : symbol_(std::move(symbol)),
      sink_(sink),
      market_data_(market_data),
      engine_(),
      worker_([this] { run(); }) {}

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

void SymbolEngineActor::subscribe(SessionId session, marketdata::MarketDataDeliverFn deliver,
                                   std::size_t depth) {
    queue_.push(ActorMessage{SubscribeMsg{session, std::move(deliver), depth}});
}

void SymbolEngineActor::unsubscribe(SessionId session) {
    queue_.push(ActorMessage{UnsubscribeMsg{session}});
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
                } else if constexpr (std::is_same_v<T, CancelMsg>) {
                    handle_cancel(m);
                } else if constexpr (std::is_same_v<T, SubscribeMsg>) {
                    handle_subscribe(m);
                } else {
                    handle_unsubscribe(m);
                }
            },
            *msg);
    }
}

void SymbolEngineActor::handle_submit(const SubmitMsg& msg) {
    exchange::SubmitResult result = engine_.submit_order(msg.req);

    if (result.status == exchange::OrderStatus::Rejected) {
        log_event("rejected", msg.router_id, symbol_);
        sink_.publish_for_order(msg.router_id, OutboundReject{result.reject_reason, msg.router_id});
        return;
    }

    log_event("acked", msg.router_id, symbol_);
    sink_.publish_for_order(msg.router_id, OutboundAck{msg.router_id});

    exchange::Side resting_side = (msg.req.side == exchange::Side::Buy) ? exchange::Side::Sell : exchange::Side::Buy;
    std::set<exchange::Price> touched_resting_levels;
    for (const auto& fill : result.fills) {
        log_event("filled", msg.router_id, symbol_ + " qty=" + std::to_string(fill.trade_qty));
        apply_fill(fill, msg.router_id);
        publish_trade(fill.trade_price, fill.trade_qty);
        touched_resting_levels.insert(fill.trade_price);
    }
    for (exchange::Price price : touched_resting_levels) {
        publish_book_update(resting_side, price);
    }

    if (result.resting_qty > 0) {
        engine_id_by_router_id_[msg.router_id] = result.id;
        resting_by_engine_id_[result.id] =
            RestingEntry{msg.router_id, result.resting_qty, msg.req.side, msg.req.price};
        publish_book_update(msg.req.side, msg.req.price);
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
            OutboundFill{resting_router_id, incoming_router_id, fill.trade_price, fill.trade_qty,
                         fill.sequence});
    }
    sink_.publish_for_order(
        incoming_router_id,
        OutboundFill{incoming_router_id, resting_router_id, fill.trade_price, fill.trade_qty,
                     fill.sequence});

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
    auto resting_it = resting_by_engine_id_.find(engine_id);
    if (engine_.cancel_order(engine_id)) {
        exchange::Side side = resting_it->second.side;
        exchange::Price price = resting_it->second.price;
        resting_by_engine_id_.erase(resting_it);
        engine_id_by_router_id_.erase(it);
        sink_.forget_order(msg.router_id);
        publish_book_update(side, price);
    }
}

void SymbolEngineActor::handle_subscribe(const SubscribeMsg& msg) {
    exchange::BookSnapshot snapshot = engine_.get_book_snapshot(msg.depth);
    // market_sequence_'s current value (before any increment) is exactly
    // "the sequence of the most recently published event" -- the snapshot
    // and the live feed share one counter, so the first live event this
    // subscriber sees afterward is always this value + 1, with no gap.
    msg.deliver(marketdata::MarketDataEvent{marketdata::SnapshotEvent{
        symbol_, market_sequence_, std::move(snapshot.bids), std::move(snapshot.asks)}});
    market_data_.subscribe(symbol_, msg.session, msg.deliver);
}

void SymbolEngineActor::handle_unsubscribe(const UnsubscribeMsg& msg) {
    market_data_.unsubscribe(symbol_, msg.session);
}

std::uint64_t SymbolEngineActor::next_market_sequence() { return ++market_sequence_; }

exchange::Qty SymbolEngineActor::level_qty_at(exchange::Side side, exchange::Price price) {
    exchange::BookSnapshot snapshot = engine_.get_book_snapshot();
    const auto& levels = (side == exchange::Side::Buy) ? snapshot.bids : snapshot.asks;
    for (const auto& level : levels) {
        if (level.price == price) return level.aggregate_qty;
    }
    return 0;
}

void SymbolEngineActor::publish_trade(exchange::Price price, exchange::Qty qty) {
    market_data_.publish(symbol_,
                          marketdata::MarketDataEvent{marketdata::TradeEvent{
                              symbol_, next_market_sequence(), price, qty}});
}

void SymbolEngineActor::publish_book_update(exchange::Side side, exchange::Price price) {
    exchange::Qty qty = level_qty_at(side, price);
    market_data_.publish(symbol_,
                          marketdata::MarketDataEvent{marketdata::BookUpdateEvent{
                              symbol_, next_market_sequence(), side, price, qty}});
}

}  // namespace exchange::server
