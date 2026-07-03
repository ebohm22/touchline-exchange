#include "exchange/server/observer/observer_server.hpp"

#include <future>
#include <utility>

namespace exchange::server::observer {

ObserverServer::ObserverServer(ObserverServerConfig config,
                               exchange::observer::SeasonRecording& recording)
    : config_(std::move(config)),
      recording_(recording),
      work_guard_(boost::asio::make_work_guard(io_context_)),
      acceptor_(io_context_, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), config_.port)),
      accept_strand_(boost::asio::make_strand(acceptor_.get_executor())) {}

ObserverServer::~ObserverServer() { stop(); }

void ObserverServer::run() {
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

void ObserverServer::do_accept() {
    acceptor_.async_accept(boost::asio::bind_executor(
        accept_strand_, [this](boost::beast::error_code ec, WsTcpSocket socket) {
            if (ec) return;  // acceptor closed (stop() in progress) or a transient error

            auto handler = std::make_shared<ObserverConnection>(
                boost::beast::websocket::stream<WsTcpStream>(std::move(socket)), recording_,
                config_.batch_size);
            {
                std::lock_guard<std::mutex> lock(handlers_mutex_);
                handlers_.push_back(handler);
            }
            handler->start();

            do_accept();
        }));
}

void ObserverServer::stop() {
    std::call_once(stop_once_, [this] {
        // Same discipline as every acceptor in this codebase: close()
        // must run on the accept strand, serialized against the re-arming
        // async_accept, or the two race on the acceptor's socket state.
        std::promise<void> acceptor_closed;
        boost::asio::post(accept_strand_, [this, &acceptor_closed] {
            boost::system::error_code ec;
            acceptor_.close(ec);
            acceptor_closed.set_value();
        });
        acceptor_closed.get_future().wait();

        std::vector<std::shared_ptr<ObserverConnection>> handlers_copy;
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

}  // namespace exchange::server::observer
