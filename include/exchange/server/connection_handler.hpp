#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <string>

#include <asio.hpp>

#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"

namespace exchange::server {

// One instance per accepted TCP connection. Owns the socket, does async
// line-framed reads (split on '\n'), parses each line via protocol_codec,
// routes valid messages through OrderRouter -- the only thing a connection
// handler ever touches, never a MatchingEngine or a symbol's queue directly
// -- and is itself the delivery target registered with OutboundSink for its
// SessionId.
//
// OutboundSink::publish_for_order fires from a SymbolEngineActor worker
// thread, not an Asio I/O thread -- deliver() posts the actual socket write
// onto this connection's own strand, it never writes inline from the actor
// thread.
class ConnectionHandler : public std::enable_shared_from_this<ConnectionHandler> {
public:
    ConnectionHandler(asio::ip::tcp::socket socket, OrderRouter& router, OutboundSink& sink,
                       SessionId session_id);

    void start();

    // Closes the socket and disconnects the session. Idempotent. Safe to
    // call from any thread; the actual close happens on this connection's
    // own strand (never inline from a caller thread -- same rule as
    // delivery). on_closed (if given) runs after the close completes, still
    // on the strand -- this is what lets ExchangeServer's shutdown
    // sequencing wait for every connection to close before tearing down the
    // io_context, which a ConnectionHandler kept alive only by
    // OutboundSink's registered DeliverFn would otherwise outlive.
    void shutdown(std::function<void()> on_closed = nullptr);

private:
    void do_read();
    void handle_line(std::string line);
    void do_write(std::string line);
    void write_next();
    void close();

    asio::ip::tcp::socket socket_;
    asio::strand<asio::any_io_executor> strand_;
    asio::streambuf read_buffer_;
    OrderRouter& router_;
    OutboundSink& sink_;
    SessionId session_id_;
    std::deque<std::string> write_queue_;
};

}  // namespace exchange::server
