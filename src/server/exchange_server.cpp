#include "exchange/server/exchange_server.hpp"

#include <future>
#include <utility>

#include "exchange/server/symbol_registry.hpp"

namespace exchange::server {

namespace {
// Use the injected symbol set if the application layer provided one; otherwise
// load it from the configured file (fail-fast, same as symbol_registry's policy).
SymbolRegistry resolve_registry(const ExchangeServerConfig& config) {
    if (config.symbols_override.has_value()) return *config.symbols_override;
    return load_symbol_registry(config.symbol_registry_path);
}
}  // namespace

ExchangeServer::ExchangeServer(ExchangeServerConfig config, orderentry::BrokerageContext* brokerage)
    : config_(std::move(config)),
      brokerage_(brokerage),
      // Loaded eagerly (fail-fast, same rationale as symbol_registry's own
      // hard-failure policy) -- also what makes it safe to construct
      // market_data_server_ here too, so its acceptor is bound and its
      // port() is callable immediately, mirroring order entry's own
      // acceptor_ below (both must be usable before run() is ever called).
      router_(std::make_unique<OrderRouter>(resolve_registry(config_), sink_, market_data_)),
      market_data_server_(std::make_unique<marketdata::MarketDataServer>(
          marketdata::MarketDataServerConfig{config_.market_data_port, config_.io_thread_count,
                                              config_.market_data_queue_capacity},
          *router_, market_data_)),
      // Constructed here too (eagerly bound acceptor -> port() usable
      // immediately, same as the other two acceptors). Shares next_session_id_
      // with this class's TCP acceptor so gateway and TCP sessions never
      // collide on sink_.
      order_entry_ws_server_(std::make_unique<orderentry::OrderEntryWsServer>(
          orderentry::OrderEntryWsServerConfig{config_.order_entry_ws_port, config_.io_thread_count}, *router_,
          sink_, next_session_id_, brokerage_)),
      work_guard_(asio::make_work_guard(io_context_)),
      acceptor_(io_context_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), config_.port)),
      accept_strand_(asio::make_strand(acceptor_.get_executor())) {}

ExchangeServer::~ExchangeServer() { stop(); }

void ExchangeServer::run() {
    // The WebSocket market-data stack is a deliberately separate io_context
    // and thread pool from order entry's (see market_data_server.hpp) --
    // both point at the same router_/market_data_ instances, but run() for
    // each blocks its own thread.
    market_data_thread_ = std::thread([this] { market_data_server_->run(); });
    // The browser order-entry gateway is likewise its own io_context/thread
    // pool, sharing only router_/sink_.
    order_entry_ws_thread_ = std::thread([this] { order_entry_ws_server_->run(); });

    do_accept();

    std::size_t thread_count = config_.io_thread_count > 0 ? config_.io_thread_count : 1;
    for (std::size_t i = 1; i < thread_count; ++i) {
        io_threads_.emplace_back([this] { io_context_.run(); });
    }
    io_context_.run();  // this thread participates too; blocks until stop()

    for (auto& t : io_threads_) {
        if (t.joinable()) t.join();
    }
    if (market_data_thread_.joinable()) market_data_thread_.join();
    if (order_entry_ws_thread_.joinable()) order_entry_ws_thread_.join();
}

void ExchangeServer::do_accept() {
    acceptor_.async_accept(
        asio::bind_executor(accept_strand_, [this](std::error_code ec, asio::ip::tcp::socket socket) {
        if (ec) return;  // acceptor closed (stop() in progress) or a transient error

        SessionId session_id = next_session_id_.fetch_add(1);
        auto handler = std::make_shared<ConnectionHandler>(std::move(socket), *router_, sink_, session_id);
        {
            std::lock_guard<std::mutex> lock(handlers_mutex_);
            handlers_.push_back(handler);
        }
        handler->start();

        do_accept();
    }));
}

void ExchangeServer::stop() {
    std::call_once(stop_once_, [this] {
        // acceptor_.close() must run on accept_strand_, the same strand
        // do_accept()'s re-arming async_accept() uses -- calling close()
        // directly from this (arbitrary) thread would race a concurrent
        // re-arm on a different io thread (the same class of bug confirmed
        // by ThreadSanitizer on MarketDataServer's acceptor).
        std::promise<void> acceptor_closed;
        asio::post(accept_strand_, [this, &acceptor_closed] {
            std::error_code ec;
            acceptor_.close(ec);
            acceptor_closed.set_value();
        });
        acceptor_closed.get_future().wait();

        // Market data has its own independent shutdown sequence (accept,
        // then close its connections, then stop its own io_context) --
        // finish that before draining actors, so no late subscribe/publish
        // can race the actor threads being joined below.
        if (market_data_server_) market_data_server_->stop();
        // The order-entry gateway can submit orders (route_new_order -> actor),
        // so it must be fully stopped -- its connections closed -- before the
        // actors are drained and joined below, exactly like the TCP handlers.
        if (order_entry_ws_server_) order_entry_ws_server_->stop();

        std::vector<std::shared_ptr<ConnectionHandler>> handlers_copy;
        {
            std::lock_guard<std::mutex> lock(handlers_mutex_);
            handlers_copy = handlers_;
        }

        std::vector<std::future<void>> closes;
        closes.reserve(handlers_copy.size());
        for (auto& handler : handlers_copy) {
            auto promise = std::make_shared<std::promise<void>>();
            closes.push_back(promise->get_future());
            handler->shutdown([promise] { promise->set_value(); });
        }
        for (auto& f : closes) f.wait();

        if (router_) router_->shutdown_all();  // drains and joins every actor thread

        io_context_.stop();
    });
}

}  // namespace exchange::server
