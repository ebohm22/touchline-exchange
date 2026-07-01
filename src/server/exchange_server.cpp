#include "exchange/server/exchange_server.hpp"

#include <future>
#include <utility>

#include "exchange/server/symbol_registry.hpp"

namespace exchange::server {

ExchangeServer::ExchangeServer(ExchangeServerConfig config)
    : config_(std::move(config)),
      work_guard_(asio::make_work_guard(io_context_)),
      acceptor_(io_context_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), config_.port)) {}

ExchangeServer::~ExchangeServer() { stop(); }

void ExchangeServer::run() {
    SymbolRegistry registry = load_symbol_registry(config_.symbol_registry_path);
    router_ = std::make_unique<OrderRouter>(std::move(registry), sink_);

    do_accept();

    std::size_t thread_count = config_.io_thread_count > 0 ? config_.io_thread_count : 1;
    for (std::size_t i = 1; i < thread_count; ++i) {
        io_threads_.emplace_back([this] { io_context_.run(); });
    }
    io_context_.run();  // this thread participates too; blocks until stop()

    for (auto& t : io_threads_) {
        if (t.joinable()) t.join();
    }
}

void ExchangeServer::do_accept() {
    acceptor_.async_accept([this](std::error_code ec, asio::ip::tcp::socket socket) {
        if (ec) return;  // acceptor closed (stop() in progress) or a transient error

        SessionId session_id = next_session_id_.fetch_add(1);
        auto handler = std::make_shared<ConnectionHandler>(std::move(socket), *router_, sink_, session_id);
        {
            std::lock_guard<std::mutex> lock(handlers_mutex_);
            handlers_.push_back(handler);
        }
        handler->start();

        do_accept();
    });
}

void ExchangeServer::stop() {
    std::call_once(stop_once_, [this] {
        std::error_code ec;
        acceptor_.close(ec);  // stop accepting new connections first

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
