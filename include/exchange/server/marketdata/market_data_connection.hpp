#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <string>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/server/thread_safe_queue.hpp"

namespace exchange::server::marketdata {

// A concrete (non-type-erased) executor, deliberately NOT
// boost::asio::any_io_executor: strand<any_io_executor> combined with
// bind_executor on a composed Beast operation (accept/read/write) fails to
// compile in this Boost/Beast version -- any_io_executor's public interface
// doesn't provide the legacy on_work_started/on_work_finished members
// Beast's internal saved-handler machinery still relies on
// (boostorg/beast#2775). io_context::executor_type is the original,
// non-erased executor and doesn't hit this.
using WsExecutor = boost::asio::io_context::executor_type;
using WsTcpStream = boost::beast::basic_stream<boost::asio::ip::tcp, WsExecutor>;
using WsTcpSocket = boost::asio::basic_stream_socket<boost::asio::ip::tcp, WsExecutor>;
using WsAcceptor = boost::asio::basic_socket_acceptor<boost::asio::ip::tcp, WsExecutor>;

// One instance per accepted WebSocket connection. WS framing already gives
// message boundaries, so unlike order entry's ConnectionHandler there's no
// manual line-splitting: one async_read() call yields one client request.
//
// The outbound side is bounded (try_push, not push): a delivery callback
// fires from a SymbolEngineActor worker thread whenever a subscribed symbol
// publishes, and it must never block that thread. If this connection's own
// queue is full -- a slow or stalled subscriber -- the callback disconnects
// this session rather than blocking the publisher or growing memory without
// bound (an honest disconnect signal beats silently dropping a message,
// since dropping would defeat gap detection).
class MarketDataConnection : public std::enable_shared_from_this<MarketDataConnection> {
public:
    MarketDataConnection(boost::beast::websocket::stream<WsTcpStream> ws, OrderRouter& router,
                          MarketDataPublisher& publisher, SessionId session_id,
                          std::size_t outbound_queue_capacity = 500);

    void start();

    // Same shape as ConnectionHandler::shutdown: idempotent, safe from any
    // thread, actual close happens on this connection's own strand, and
    // on_closed (if given) runs after the close completes so a caller can
    // wait for it before tearing down the io_context.
    void shutdown(std::function<void()> on_closed = nullptr);

private:
    void do_read();
    void handle_message(std::string line);
    void do_write();
    void queue_immediate(std::string json_line);
    void kick_write();
    void close();
    MarketDataDeliverFn deliver_fn();

    boost::beast::websocket::stream<WsTcpStream> ws_;
    boost::asio::strand<WsExecutor> strand_;
    boost::beast::flat_buffer read_buffer_;
    OrderRouter& router_;
    MarketDataPublisher& publisher_;
    SessionId session_id_;
    std::deque<std::string> immediate_queue_;      // synchronous replies (errors), unbounded
    ThreadSafeQueue<MarketDataEvent> outbound_queue_;  // broadcast events, bounded
    std::string current_write_;
    bool writing_ = false;
};

}  // namespace exchange::server::marketdata
