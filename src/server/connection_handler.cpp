#include "exchange/server/connection_handler.hpp"

#include <istream>
#include <type_traits>
#include <utility>
#include <variant>

#include "exchange/server/protocol/protocol_codec.hpp"
#include "exchange/server/protocol/wire_types.hpp"

namespace exchange::server {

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

protocol::ServerMessage to_server_message(const OutboundEvent& event) {
    return std::visit(
        [](auto&& e) -> protocol::ServerMessage {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, OutboundAck>) {
                return protocol::AckPayload{e.order_id};
            } else if constexpr (std::is_same_v<T, OutboundFill>) {
                return protocol::FillPayload{e.order_id, e.counterparty_id, e.price, e.qty};
            } else {
                return protocol::RejectPayload{reject_reason_to_string(e.reason)};
            }
        },
        event);
}

}  // namespace

ConnectionHandler::ConnectionHandler(asio::ip::tcp::socket socket, OrderRouter& router, OutboundSink& sink,
                                      SessionId session_id)
    : socket_(std::move(socket)),
      strand_(asio::make_strand(socket_.get_executor())),
      router_(router),
      sink_(sink),
      session_id_(session_id) {}

void ConnectionHandler::start() {
    auto self = shared_from_this();
    sink_.connect_session(session_id_, [this, self](OutboundEvent event) {
        asio::post(strand_, [this, self, event = std::move(event)]() mutable {
            do_write(protocol::serialize(to_server_message(event)) + "\n");
        });
    });
    do_read();
}

void ConnectionHandler::do_read() {
    auto self = shared_from_this();
    asio::async_read_until(
        socket_, read_buffer_, '\n',
        asio::bind_executor(strand_, [this, self](std::error_code ec, std::size_t /*length*/) {
            if (ec) {
                close();
                return;
            }
            std::istream is(&read_buffer_);
            std::string line;
            std::getline(is, line);
            handle_line(std::move(line));
            do_read();
        }));
}

void ConnectionHandler::handle_line(std::string line) {
    auto parsed = protocol::parse_client_message(line);
    if (std::holds_alternative<protocol::ParseError>(parsed)) {
        do_write(protocol::serialize(protocol::ServerMessage{
                     protocol::RejectPayload{std::get<protocol::ParseError>(parsed).message}}) +
                 "\n");
        return;
    }

    auto msg = std::get<protocol::ClientMessage>(parsed);
    std::visit(
        [this](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, protocol::NewOrderMessage>) {
                exchange::OrderRequest req{m.side, m.order_type, m.price, m.qty};
                auto [result, id] = router_.route_new_order(m.symbol, req, session_id_);
                (void)id;
                if (result == RouteResult::UnknownSymbol) {
                    do_write(protocol::serialize(
                                 protocol::ServerMessage{protocol::RejectPayload{"unknown_symbol"}}) +
                             "\n");
                }
            } else {
                auto result = router_.route_cancel(m.symbol, m.order_id);
                if (result == RouteResult::UnknownSymbol) {
                    do_write(protocol::serialize(
                                 protocol::ServerMessage{protocol::RejectPayload{"unknown_symbol"}}) +
                             "\n");
                }
            }
        },
        msg);
}

void ConnectionHandler::do_write(std::string line) {
    bool idle = write_queue_.empty();
    write_queue_.push_back(std::move(line));
    if (idle) write_next();
}

void ConnectionHandler::write_next() {
    auto self = shared_from_this();
    asio::async_write(socket_, asio::buffer(write_queue_.front()),
                       asio::bind_executor(strand_, [this, self](std::error_code ec, std::size_t) {
                           if (ec) {
                               close();
                               return;
                           }
                           write_queue_.pop_front();
                           if (!write_queue_.empty()) write_next();
                       }));
}

void ConnectionHandler::shutdown(std::function<void()> on_closed) {
    auto self = shared_from_this();
    asio::post(strand_, [this, self, on_closed = std::move(on_closed)]() {
        close();
        if (on_closed) on_closed();
    });
}

void ConnectionHandler::close() {
    std::error_code ec;
    socket_.close(ec);
    sink_.disconnect_session(session_id_);
}

}  // namespace exchange::server
