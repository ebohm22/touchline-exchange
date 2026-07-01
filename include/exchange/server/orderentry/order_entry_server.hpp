#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "exchange/server/order_router.hpp"
#include "exchange/server/orderentry/order_entry_connection.hpp"
#include "exchange/server/outbound_sink.hpp"

namespace exchange::server::orderentry {

struct OrderEntryWsServerConfig {
    unsigned short port = 0;  // 0 = let the OS pick an ephemeral port
    std::size_t io_thread_count = 1;
};

// The browser-facing order-entry WebSocket listener. A third, deliberately
// separate io_context/thread pool alongside the TCP order-entry acceptor and
// the market-data WebSocket acceptor -- it shares only the OrderRouter and
// OutboundSink instances with the TCP path.
//
// SessionId allocation is NOT owned here: it draws from a counter shared with
// the TCP acceptor, because both register their connections on the same
// OutboundSink and their ids must be globally unique there (a gateway session
// and a TCP session that collided on one id would misroute each other's
// acks/fills).
class OrderEntryWsServer {
public:
    // brokerage is optional (nullptr -> account-free gateway). When present it is
    // passed to every accepted connection, turning the gateway into the Phase 6
    // brokerage front-end. Non-owning: the caller (ExchangeServer) outlives it.
    OrderEntryWsServer(OrderEntryWsServerConfig config, OrderRouter& router, OutboundSink& sink,
                       std::atomic<SessionId>& session_counter, BrokerageContext* brokerage = nullptr);
    ~OrderEntryWsServer();

    OrderEntryWsServer(const OrderEntryWsServer&) = delete;
    OrderEntryWsServer& operator=(const OrderEntryWsServer&) = delete;

    // Blocking: starts accepting connections and runs until stop() is called
    // (from another thread).
    void run();

    // Stop accepting first, then close every existing connection, then stop
    // the io_context so run() returns. Idempotent; safe from any thread.
    void stop();

    unsigned short port() const { return acceptor_.local_endpoint().port(); }

private:
    void do_accept();

    OrderEntryWsServerConfig config_;
    OrderRouter& router_;
    OutboundSink& sink_;
    std::atomic<SessionId>& session_counter_;
    BrokerageContext* brokerage_;
    boost::asio::io_context io_context_;
    // Same rationale as MarketDataServer/ExchangeServer's work_guard_: keeps
    // run() from returning "out of work" between accepts and stranding a
    // later-posted shutdown task.
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
    WsAcceptor acceptor_;
    // acceptor_.close() (from stop(), on an arbitrary thread) must run on the
    // same strand as do_accept()'s re-arming async_accept() -- the same
    // acceptor-close race ThreadSanitizer confirmed on MarketDataServer.
    boost::asio::strand<WsExecutor> accept_strand_;
    std::vector<std::thread> io_threads_;
    std::mutex handlers_mutex_;
    std::vector<std::shared_ptr<OrderEntryWsConnection>> handlers_;
    std::once_flag stop_once_;
};

}  // namespace exchange::server::orderentry
