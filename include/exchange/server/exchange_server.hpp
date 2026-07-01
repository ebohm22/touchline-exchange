#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <asio.hpp>

#include "exchange/server/connection_handler.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/marketdata/market_data_server.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/orderentry/order_entry_server.hpp"
#include "exchange/server/outbound_sink.hpp"

namespace exchange::server {

struct ExchangeServerConfig {
    std::filesystem::path symbol_registry_path;
    unsigned short port = 0;             // order-entry TCP port; 0 = OS-assigned
    unsigned short market_data_port = 0;  // WebSocket market-data port; 0 = OS-assigned
    unsigned short order_entry_ws_port = 0;  // browser order-entry WebSocket port; 0 = OS-assigned
    std::size_t io_thread_count = 1;
    std::size_t market_data_queue_capacity = 500;  // per-subscriber bounded queue; tests may shrink this
};

// The top-level process wiring: loads the symbol registry, builds the
// OrderRouter (which spins up one SymbolEngineActor thread per symbol),
// binds the acceptor, and runs a small pool of Asio I/O threads. This is a
// deliberately different concurrency domain from the per-symbol engine
// threads -- connection handling is I/O-bound and asynchronous; matching is
// CPU-bound and one dedicated thread per symbol.
class ExchangeServer {
public:
    explicit ExchangeServer(ExchangeServerConfig config);
    ~ExchangeServer();

    ExchangeServer(const ExchangeServer&) = delete;
    ExchangeServer& operator=(const ExchangeServer&) = delete;

    // Blocking: loads the registry, starts accepting connections, and runs
    // until stop() is called (from another thread) or the process is asked
    // to shut down.
    void run();

    // Stop order matters for "no in-flight order lost": stop accepting new
    // connections first, then close every existing connection, then drain
    // and join every SymbolEngineActor, then stop the io_context so run()
    // returns. Idempotent; safe to call from any thread.
    void stop();

    unsigned short port() const { return acceptor_.local_endpoint().port(); }
    unsigned short market_data_port() const { return market_data_server_->port(); }
    unsigned short order_entry_ws_port() const { return order_entry_ws_server_->port(); }

private:
    void do_accept();

    ExchangeServerConfig config_;
    RecordingOutboundSink sink_;
    marketdata::MarketDataPublisher market_data_;
    // Declared before the WS gateway below: the gateway binds a reference to
    // it, so it must be constructed first. Shared with this class's own TCP
    // acceptor -- both register on sink_ and need globally-unique session ids.
    std::atomic<SessionId> next_session_id_{0};
    std::unique_ptr<OrderRouter> router_;
    std::unique_ptr<marketdata::MarketDataServer> market_data_server_;
    std::thread market_data_thread_;
    std::unique_ptr<orderentry::OrderEntryWsServer> order_entry_ws_server_;
    std::thread order_entry_ws_thread_;
    asio::io_context io_context_;
    // Keeps io_context_.run() alive even when there's momentarily no
    // outstanding accept/read/write work (e.g. between a client's natural
    // disconnect and stop()'s own shutdown handshake being posted) --
    // without this, run() can return on its own "out of work," and a
    // shutdown task posted afterward would never be serviced by any thread.
    asio::executor_work_guard<asio::io_context::executor_type> work_guard_;
    asio::ip::tcp::acceptor acceptor_;
    // Serializes acceptor_.close() (stop(), called from an arbitrary thread)
    // against do_accept()'s own re-arming async_accept() (which can run on
    // any io thread when io_thread_count > 1) -- both touch the acceptor's
    // internal socket state, and closing without this would race the same
    // way MarketDataServer's acceptor was confirmed to (ThreadSanitizer).
    asio::strand<asio::any_io_executor> accept_strand_;
    std::vector<std::thread> io_threads_;
    std::mutex handlers_mutex_;
    std::vector<std::shared_ptr<ConnectionHandler>> handlers_;
    std::once_flag stop_once_;
};

}  // namespace exchange::server
