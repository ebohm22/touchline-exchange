#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "exchange/server/marketdata/market_data_connection.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"

namespace exchange::server::marketdata {

struct MarketDataServerConfig {
    unsigned short port = 0;  // 0 = let the OS pick an ephemeral port
    std::size_t io_thread_count = 1;
    std::size_t outbound_queue_capacity = 500;
};

// The WebSocket half of the process, separate from ExchangeServer's
// standalone-Asio order-entry stack -- a deliberately different io_context,
// running its own thread pool, wired to the SAME OrderRouter and
// MarketDataPublisher instances ExchangeServer owns (both transports must
// route to the identical actors and subscriber registry).
class MarketDataServer {
public:
    MarketDataServer(MarketDataServerConfig config, OrderRouter& router, MarketDataPublisher& publisher);
    ~MarketDataServer();

    MarketDataServer(const MarketDataServer&) = delete;
    MarketDataServer& operator=(const MarketDataServer&) = delete;

    // Blocking: starts accepting connections and runs until stop() is called
    // (from another thread).
    void run();

    // Stop accepting first, then close every existing connection, then stop
    // the io_context so run() returns. Idempotent; safe from any thread.
    void stop();

    unsigned short port() const { return acceptor_.local_endpoint().port(); }

private:
    void do_accept();

    MarketDataServerConfig config_;
    OrderRouter& router_;
    MarketDataPublisher& publisher_;
    boost::asio::io_context io_context_;
    // Same rationale as ExchangeServer's work_guard_: without this,
    // io_context_.run() can return on its own "out of work" between accepts,
    // stranding a later-posted shutdown task with no thread left to service
    // it.
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
    WsAcceptor acceptor_;
    // Serializes acceptor_.close() (stop(), called from an arbitrary thread)
    // against do_accept()'s own re-arming async_accept() (which can run on
    // any io thread when io_thread_count > 1) -- both touch the acceptor's
    // internal socket state, and a plain post() without a strand does not
    // prevent them from running concurrently on two different io threads.
    boost::asio::strand<WsExecutor> accept_strand_;
    std::vector<std::thread> io_threads_;
    std::atomic<SessionId> next_session_id_{0};
    std::mutex handlers_mutex_;
    std::vector<std::shared_ptr<MarketDataConnection>> handlers_;
    std::once_flag stop_once_;
};

}  // namespace exchange::server::marketdata
