#include "exchange/server/marketdata/market_data_server.hpp"

#include <future>
#include <utility>

namespace exchange::server::marketdata {

MarketDataServer::MarketDataServer(MarketDataServerConfig config, OrderRouter& router,
                                    MarketDataPublisher& publisher)
    : config_(std::move(config)),
      router_(router),
      publisher_(publisher),
      work_guard_(boost::asio::make_work_guard(io_context_)),
      acceptor_(io_context_, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), config_.port)),
      accept_strand_(boost::asio::make_strand(acceptor_.get_executor())) {}

MarketDataServer::~MarketDataServer() { stop(); }

void MarketDataServer::run() {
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

void MarketDataServer::do_accept() {
    acceptor_.async_accept(boost::asio::bind_executor(accept_strand_, [this](boost::beast::error_code ec,
                                                                              WsTcpSocket socket) {
        if (ec) return;  // acceptor closed (stop() in progress) or a transient error

        SessionId session_id = next_session_id_.fetch_add(1);
        auto handler = std::make_shared<MarketDataConnection>(
            boost::beast::websocket::stream<WsTcpStream>(std::move(socket)), router_, publisher_, session_id,
            config_.outbound_queue_capacity);
        {
            std::lock_guard<std::mutex> lock(handlers_mutex_);
            handlers_.push_back(handler);
        }
        handler->start();

        do_accept();
    }));
}

void MarketDataServer::stop() {
    std::call_once(stop_once_, [this] {
        // acceptor_ is not safe to close() from an arbitrary calling thread
        // while its own io_context thread(s) may be mid-way through
        // initiating the next async_accept() on the same object (confirmed
        // by ThreadSanitizer: a real data race, not just a theoretical one).
        // do_accept()'s re-arming call runs on accept_strand_, so the close
        // must go through that same strand -- a plain post() onto the
        // io_context alone would not prevent it from running concurrently
        // with a re-arm on a different io thread.
        std::promise<void> acceptor_closed;
        boost::asio::post(accept_strand_, [this, &acceptor_closed] {
            boost::system::error_code ec;
            acceptor_.close(ec);
            acceptor_closed.set_value();
        });
        acceptor_closed.get_future().wait();

        std::vector<std::shared_ptr<MarketDataConnection>> handlers_copy;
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

}  // namespace exchange::server::marketdata
