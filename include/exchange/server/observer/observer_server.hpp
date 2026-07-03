#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "exchange/observer/season_recording.hpp"
#include "exchange/server/observer/observer_connection.hpp"

namespace exchange::server::observer {

struct ObserverServerConfig {
    unsigned short port = 0;  // 0 = let the OS pick an ephemeral port
    std::size_t io_thread_count = 1;
    std::size_t batch_size = 256;  // max events per outbound WS frame
};

// The observer feed's listener (plan 2.3 / 3.1): a fourth, deliberately
// separate io_context stack, a distinct port, and an
// elevated-access protocol -- it reveals every account's identity alongside
// every trade, which the public market-data feed never does. It touches
// NOTHING but the SeasonRecording: no OrderRouter, no OutboundSink, no
// ledger -- read-only by construction, so no code path from here can submit
// an order or mutate exchange/ledger state (plan 3.5). Keeping it a separate
// component (not a mode of an existing channel) is what preserves the
// per-broker privacy model for any future human brokers.
class ObserverServer {
public:
    ObserverServer(ObserverServerConfig config, exchange::observer::SeasonRecording& recording);
    ~ObserverServer();

    ObserverServer(const ObserverServer&) = delete;
    ObserverServer& operator=(const ObserverServer&) = delete;

    // Blocking: accepts subscribers and runs until stop() is called (from
    // another thread).
    void run();

    // Stop accepting first, then close every existing connection, then stop
    // the io_context so run() returns. Idempotent; safe from any thread.
    void stop();

    unsigned short port() const { return acceptor_.local_endpoint().port(); }

private:
    void do_accept();

    ObserverServerConfig config_;
    exchange::observer::SeasonRecording& recording_;
    boost::asio::io_context io_context_;
    // Same rationale as MarketDataServer's work_guard_: without it,
    // io_context_.run() can return on its own "out of work" between accepts.
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
    WsAcceptor acceptor_;
    // Serializes acceptor_.close() (stop(), arbitrary thread) against
    // do_accept()'s own re-arm -- the same TSan-confirmed race every other
    // acceptor in this codebase guards against.
    boost::asio::strand<WsExecutor> accept_strand_;
    std::vector<std::thread> io_threads_;
    std::mutex handlers_mutex_;
    std::vector<std::shared_ptr<ObserverConnection>> handlers_;
    std::once_flag stop_once_;
};

}  // namespace exchange::server::observer
