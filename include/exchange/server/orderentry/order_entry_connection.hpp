#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

namespace exchange::server::orderentry {

// Concrete (non-type-erased) Beast executor, for the same reason the
// market-data stack uses one: strand<any_io_executor> + bind_executor on a
// composed Beast operation fails to compile in this Boost/Beast version.
// Declared here independently of the market-data typedefs so the two
// WebSocket stacks stay decoupled -- they happen to resolve to the same
// underlying type, but neither includes the other's header.
using WsExecutor = boost::asio::io_context::executor_type;
using WsTcpStream = boost::beast::basic_stream<boost::asio::ip::tcp, WsExecutor>;
using WsTcpSocket = boost::asio::basic_stream_socket<boost::asio::ip::tcp, WsExecutor>;
using WsAcceptor = boost::asio::basic_socket_acceptor<boost::asio::ip::tcp, WsExecutor>;

// One instance per accepted order-entry WebSocket connection -- the
// browser-reachable counterpart to the plain-TCP ConnectionHandler. It routes
// new_order/cancel through the SAME OrderRouter and registers on the SAME
// OutboundSink as ConnectionHandler (this is the concrete proof that
// OrderRouter is transport-agnostic), so a browser and a script client are
// indistinguishable to the matching path.
//
// Unlike ConnectionHandler there is no manual line-splitting: WebSocket
// framing already delimits messages, so one async_read yields one request
// (same as MarketDataConnection). The outbound side is a plain unbounded write
// queue rather than the bounded broadcast queue market data needs -- order
// entry is request/response, not fan-out, so there is no slow-consumer flood
// to bound against.
//
// client_tag handling lives entirely here: a browser-supplied correlation
// token is remembered per assigned order id and echoed back on that order's
// ack/fill, so nothing about it leaks into OrderRouter/OutboundSink/the actor.
class OrderEntryWsConnection : public std::enable_shared_from_this<OrderEntryWsConnection> {
public:
    OrderEntryWsConnection(boost::beast::websocket::stream<WsTcpStream> ws, OrderRouter& router,
                           OutboundSink& sink, SessionId session_id);

    void start();

    // Same shape as ConnectionHandler/MarketDataConnection::shutdown:
    // idempotent, safe from any thread, the actual close happens on this
    // connection's own strand, and on_closed (if given) runs after the close
    // completes so shutdown sequencing can wait for it.
    void shutdown(std::function<void()> on_closed = nullptr);

private:
    void do_read();
    void handle_message(std::string frame);
    void deliver(OutboundEvent event);
    std::optional<std::string> lookup_tag(exchange::OrderId id) const;
    void enqueue(std::string json_line);
    void write_next();
    void close();

    boost::beast::websocket::stream<WsTcpStream> ws_;
    boost::asio::strand<WsExecutor> strand_;
    boost::beast::flat_buffer read_buffer_;
    OrderRouter& router_;
    OutboundSink& sink_;
    SessionId session_id_;
    std::deque<std::string> write_queue_;
    // order id -> the client_tag the submitter attached. Touched only on
    // strand_ (route happens in handle_message on the strand; deliver posts to
    // the strand before it reads this), so it needs no lock.
    std::unordered_map<exchange::OrderId, std::string> tag_by_order_id_;
};

}  // namespace exchange::server::orderentry
