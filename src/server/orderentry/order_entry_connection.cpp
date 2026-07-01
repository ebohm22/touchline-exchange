#include "exchange/server/orderentry/order_entry_connection.hpp"

#include <type_traits>
#include <utility>
#include <variant>

#include "exchange/order_request.hpp"
#include "exchange/server/orderentry/gateway_codec.hpp"
#include "exchange/server/protocol/protocol_codec.hpp"
#include "exchange/server/protocol/wire_types.hpp"

namespace exchange::server::orderentry {

namespace {

std::string reject_reason_to_string(exchange::RejectReason reason) {
    switch (reason) {
        case exchange::RejectReason::None: return "none";
        case exchange::RejectReason::BadQty: return "invalid_qty";
        case exchange::RejectReason::BadPrice: return "invalid_price";
        case exchange::RejectReason::BadSide: return "invalid_side";
        case exchange::RejectReason::UnknownType: return "unknown_type";
    }
    return "unknown";
}

}  // namespace

OrderEntryWsConnection::OrderEntryWsConnection(boost::beast::websocket::stream<WsTcpStream> ws,
                                               OrderRouter& router, OutboundSink& sink, SessionId session_id)
    : ws_(std::move(ws)),
      strand_(boost::asio::make_strand(ws_.get_executor())),
      router_(router),
      sink_(sink),
      session_id_(session_id) {}

void OrderEntryWsConnection::start() {
    auto self = shared_from_this();
    // Register as this session's delivery target BEFORE the first read can
    // route an order -- OutboundSink resolves an order's owner to this
    // callback. The callback fires from a SymbolEngineActor worker thread, so
    // it only hops the event onto our strand; the socket write happens there,
    // never inline from the actor thread (same rule as ConnectionHandler).
    sink_.connect_session(session_id_, [this, self](OutboundEvent event) {
        boost::asio::post(strand_, [this, self, event = std::move(event)]() mutable { deliver(std::move(event)); });
    });

    ws_.async_accept(boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec) {
        if (ec) {
            close();
            return;
        }
        ws_.text(true);
        do_read();
    }));
}

void OrderEntryWsConnection::do_read() {
    auto self = shared_from_this();
    ws_.async_read(read_buffer_, boost::asio::bind_executor(
                                     strand_, [this, self](boost::beast::error_code ec, std::size_t) {
                                         if (ec) {
                                             close();
                                             return;
                                         }
                                         std::string frame = boost::beast::buffers_to_string(read_buffer_.data());
                                         read_buffer_.consume(read_buffer_.size());
                                         handle_message(std::move(frame));
                                         do_read();
                                     }));
}

void OrderEntryWsConnection::handle_message(std::string frame) {
    auto parsed = parse_gateway_request(frame);
    if (std::holds_alternative<protocol::ParseError>(parsed)) {
        // A parse failure means we never recovered a client_tag, so none is
        // echoed here.
        enqueue(serialize_gateway_message(
            protocol::ServerMessage{protocol::RejectPayload{std::get<protocol::ParseError>(parsed).message}},
            std::nullopt));
        return;
    }

    auto request = std::get<GatewayRequest>(parsed);
    const auto& tag = request.client_tag;
    std::visit(
        [this, &tag](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, protocol::NewOrderMessage>) {
                exchange::OrderRequest req{m.side, m.order_type, m.price, m.qty};
                auto [result, id] = router_.route_new_order(m.symbol, req, session_id_);
                if (result == RouteResult::UnknownSymbol) {
                    enqueue(serialize_gateway_message(
                        protocol::ServerMessage{protocol::RejectPayload{"unknown_symbol"}}, tag));
                } else if (tag.has_value()) {
                    // Remember the correlation for this order's async
                    // ack/fill. The engine's own reject (bad qty/price) comes
                    // back as an OutboundReject that carries no order id, so
                    // it cannot be re-tagged -- documented in deliver().
                    tag_by_order_id_[id] = *tag;
                }
            } else {
                auto result = router_.route_cancel(m.symbol, m.order_id);
                if (result == RouteResult::UnknownSymbol) {
                    enqueue(serialize_gateway_message(
                        protocol::ServerMessage{protocol::RejectPayload{"unknown_symbol"}}, tag));
                }
            }
        },
        request.message);
}

void OrderEntryWsConnection::deliver(OutboundEvent event) {
    // Runs on strand_. Convert the internal outbound event to a wire message,
    // splicing back the client_tag for the order it names. Ack/fill carry the
    // order id so they can be re-tagged; OutboundReject does not (the engine
    // rejects before an id is meaningful to the client), so an engine reject
    // reaches the browser untagged -- rare, and the UI surfaces it globally.
    auto [msg, tag] = std::visit(
        [this](auto&& e) -> std::pair<protocol::ServerMessage, std::optional<std::string>> {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, OutboundAck>) {
                return {protocol::AckPayload{e.order_id}, lookup_tag(e.order_id)};
            } else if constexpr (std::is_same_v<T, OutboundFill>) {
                return {protocol::FillPayload{e.order_id, e.counterparty_id, e.price, e.qty},
                        lookup_tag(e.order_id)};
            } else {
                return {protocol::RejectPayload{reject_reason_to_string(e.reason)}, std::nullopt};
            }
        },
        event);
    enqueue(serialize_gateway_message(msg, tag));
}

std::optional<std::string> OrderEntryWsConnection::lookup_tag(exchange::OrderId id) const {
    auto it = tag_by_order_id_.find(id);
    if (it == tag_by_order_id_.end()) return std::nullopt;
    return it->second;
}

void OrderEntryWsConnection::enqueue(std::string json_line) {
    bool idle = write_queue_.empty();
    write_queue_.push_back(std::move(json_line));
    if (idle) write_next();
}

void OrderEntryWsConnection::write_next() {
    auto self = shared_from_this();
    ws_.async_write(boost::asio::buffer(write_queue_.front()),
                     boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec, std::size_t) {
                         if (ec) {
                             close();
                             return;
                         }
                         write_queue_.pop_front();
                         if (!write_queue_.empty()) write_next();
                     }));
}

void OrderEntryWsConnection::shutdown(std::function<void()> on_closed) {
    auto self = shared_from_this();
    boost::asio::post(strand_, [this, self, on_closed = std::move(on_closed)]() {
        close();
        if (on_closed) on_closed();
    });
}

void OrderEntryWsConnection::close() {
    boost::beast::error_code ec;
    ws_.next_layer().socket().close(ec);
    sink_.disconnect_session(session_id_);
}

}  // namespace exchange::server::orderentry
