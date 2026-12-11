#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio.hpp>
#include <boost/beast.hpp>

#include "exchange/server/web/play_api.hpp"

// Phase 13's HTTP front door: static files (the web/ bundle) + the JSON play
// API, served from the existing process. A FIFTH deliberately separate Beast
// stack (D27 extended): its own io_context, its own port, concrete
// io_context executors (D31), acceptor close serialized on the accept strand
// (D33). It touches nothing but the PlayApi seam -- no router, no sink, no
// ledger -- and is never composed into ExchangeServer.
//
// API handlers run synchronously on an io thread and may block briefly while
// the orchestrator thread processes the command (bounded by the controller's
// own semantics); io_thread_count >= 2 keeps static files responsive while a
// resolve is in flight.
namespace exchange::server::web {

using HttpExecutor = boost::asio::io_context::executor_type;
using HttpTcpStream = boost::beast::basic_stream<boost::asio::ip::tcp, HttpExecutor>;
using HttpTcpSocket = boost::asio::basic_stream_socket<boost::asio::ip::tcp, HttpExecutor>;
using HttpAcceptor = boost::asio::basic_socket_acceptor<boost::asio::ip::tcp, HttpExecutor>;

struct HttpServerConfig {
    unsigned short port = 0;      // 0 = let the OS pick (tests)
    std::size_t io_thread_count = 2;
    std::string doc_root;         // static bundle directory; "" == API only
};

class HttpConnection;

class HttpServer {
public:
    HttpServer(HttpServerConfig config, PlayApi& api);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // Blocking: serves until stop() is called from another thread.
    void run();
    // Close the acceptor (on its own strand), then stop the io_context.
    // Idempotent; safe from any thread.
    void stop();

    unsigned short port() const { return acceptor_.local_endpoint().port(); }

private:
    void do_accept();

    HttpServerConfig config_;
    PlayApi& api_;
    boost::asio::io_context io_context_;
    boost::asio::executor_work_guard<HttpExecutor> work_guard_;
    HttpAcceptor acceptor_;
    boost::asio::strand<HttpExecutor> accept_strand_;
    std::vector<std::thread> io_threads_;
    std::once_flag stop_once_;
};

}  // namespace exchange::server::web
