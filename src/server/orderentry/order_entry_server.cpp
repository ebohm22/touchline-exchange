#include "exchange/server/orderentry/order_entry_server.hpp"

#include <future>
#include <utility>

namespace exchange::server::orderentry {

OrderEntryWsServer::OrderEntryWsServer(OrderEntryWsServerConfig config, OrderRouter& router, OutboundSink& sink,
                                       std::atomic<SessionId>& session_counter, BrokerageContext* brokerage)
    : config_(std::move(config)),
      router_(router),
      sink_(sink),
      session_counter_(session_counter),
      brokerage_(brokerage),
      work_guard_(boost::asio::make_work_guard(io_context_)),
      acceptor_(io_context_, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), config_.port)),
      accept_strand_(boost::asio::make_strand(acceptor_.get_executor())) {}

OrderEntryWsServer::~OrderEntryWsServer() { stop(); }

void OrderEntryWsServer::run() {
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

void OrderEntryWsServer::do_accept() {
    acceptor_.async_accept(boost::asio::bind_executor(
        accept_strand_, [this](boost::beast::error_code ec, WsTcpSocket socket) {
            if (ec) return;  // acceptor closed (stop() in progress) or a transient error

            SessionId session_id = session_counter_.fetch_add(1);
            auto handler = std::make_shared<OrderEntryWsConnection>(
                boost::beast::websocket::stream<WsTcpStream>(std::move(socket)), router_, sink_, session_id,
                brokerage_);
            {
                std::lock_guard<std::mutex> lock(handlers_mutex_);
                handlers_.push_back(handler);
            }
            handler->start();

            do_accept();
        }));
}

void OrderEntryWsServer::stop() {
    std::call_once(stop_once_, [this] {
        // acceptor_.close() must run on accept_strand_, the same strand
        // do_accept()'s re-arming async_accept() uses -- closing from this
        // arbitrary thread would race a concurrent re-arm (the acceptor race
        // ThreadSanitizer confirmed on MarketDataServer).
        std::promise<void> acceptor_closed;
        boost::asio::post(accept_strand_, [this, &acceptor_closed] {
            boost::system::error_code ec;
            acceptor_.close(ec);
            acceptor_closed.set_value();
        });
        acceptor_closed.get_future().wait();

        std::vector<std::shared_ptr<OrderEntryWsConnection>> handlers_copy;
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

        io_context_.stop();
    });
}

}  // namespace exchange::server::orderentry
