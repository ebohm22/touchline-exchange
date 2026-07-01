// ConnectionHandler specification. Tested through a minimal harness (a raw
// io_context + acceptor + one ConnectionHandler) rather than the full
// ExchangeServer -- that full integration is covered separately.
//
// Covers protocol round-trip over a real socket, and malformed input that
// can't crash the connection or hang it.

#include <chrono>
#include <future>
#include <istream>
#include <memory>
#include <string>
#include <thread>

#include <asio.hpp>
#include <catch2/catch_test_macros.hpp>

#include "exchange/server/connection_handler.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"

using namespace exchange::server;
using namespace std::chrono_literals;

namespace {

// A tiny synchronous test client: connect, write a line, read a line.
// Test-only -- never linked into the server binary.
class TestClient {
public:
    TestClient(asio::io_context& io, unsigned short port) : socket_(io) {
        socket_.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    }

    void send_line(const std::string& line) { asio::write(socket_, asio::buffer(line + "\n")); }

    // Writes a line split across two separate TCP writes, to exercise the
    // handler's read_until framing across multiple socket reads.
    void send_line_split(const std::string& line) {
        auto mid = line.size() / 2;
        asio::write(socket_, asio::buffer(line.substr(0, mid)));
        std::this_thread::sleep_for(20ms);
        asio::write(socket_, asio::buffer(line.substr(mid) + "\n"));
    }

    std::string read_line() {
        asio::read_until(socket_, buffer_, '\n');
        std::istream is(&buffer_);
        std::string line;
        std::getline(is, line);
        return line;
    }

private:
    asio::ip::tcp::socket socket_;
    asio::streambuf buffer_;
};

// Runs an io_context that accepts exactly one connection and hands it to a
// ConnectionHandler wired to the given router/sink. Owns everything needed
// to keep that handler alive for the test's duration.
class TestServer {
public:
    TestServer(OrderRouter& router, OutboundSink& sink, SessionId session_id)
        : work_guard_(asio::make_work_guard(io_)),
          acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0)) {
        acceptor_.async_accept([this, &router, &sink, session_id](std::error_code ec, asio::ip::tcp::socket socket) {
            if (ec) return;
            handler_ = std::make_shared<ConnectionHandler>(std::move(socket), router, sink, session_id);
            handler_->start();
        });
        thread_ = std::thread([this] { io_.run(); });
    }

    ~TestServer() {
        // Tear the connection down deterministically -- and WAIT for that to
        // actually finish -- before stopping/destroying the io_context.
        // Otherwise a ConnectionHandler kept alive only by OutboundSink's
        // registered DeliverFn would outlive the io_context it depends on.
        if (handler_) {
            std::promise<void> closed;
            auto future = closed.get_future();
            handler_->shutdown([&closed] { closed.set_value(); });
            future.wait();
        }
        // Without work_guard_, io_.run() can return on its own "out of work"
        // as soon as the client's socket closes naturally (this harness only
        // ever accepts one connection) -- if that happens before the
        // shutdown() above is even called, thread_ has already exited run()
        // and nothing is left to service that posted close, so future.wait()
        // above would hang forever.
        work_guard_.reset();
        io_.stop();
        if (thread_.joinable()) thread_.join();
    }

    unsigned short port() const { return acceptor_.local_endpoint().port(); }
    asio::io_context& io() { return io_; }

private:
    asio::io_context io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_guard_;
    asio::ip::tcp::acceptor acceptor_;
    std::shared_ptr<ConnectionHandler> handler_;
    std::thread thread_;
};

}  // namespace

TEST_CASE("01 a valid new_order line gets an ack line back", "[connection-handler]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestServer server(router, sink, 1);

    asio::io_context client_io;
    TestClient client(client_io, server.port());
    client.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");

    REQUIRE(client.read_line() == R"({"order_id":1,"type":"ack"})");
    router.shutdown_all();
}

TEST_CASE("02 a malformed line gets a reject and the connection stays usable", "[connection-handler]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestServer server(router, sink, 1);

    asio::io_context client_io;
    TestClient client(client_io, server.port());

    client.send_line(R"({"type":"not_a_real_type"})");
    std::string reject_line = client.read_line();
    REQUIRE(reject_line.find(R"("type":"reject")") != std::string::npos);

    // The connection must still work after a bad line.
    client.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(client.read_line() == R"({"order_id":1,"type":"ack"})");
    router.shutdown_all();
}

TEST_CASE("03 an unknown symbol gets a reject, not a crash", "[connection-handler]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestServer server(router, sink, 1);

    asio::io_context client_io;
    TestClient client(client_io, server.port());
    client.send_line(
        R"({"type":"new_order","symbol":"NOPE","side":"buy","price":10000,"qty":5,"order_type":"limit"})");

    REQUIRE(client.read_line() == R"({"reason":"unknown_symbol","type":"reject"})");
    router.shutdown_all();
}

TEST_CASE("04 a line split across two TCP writes is still framed correctly", "[connection-handler]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestServer server(router, sink, 1);

    asio::io_context client_io;
    TestClient client(client_io, server.port());
    client.send_line_split(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");

    REQUIRE(client.read_line() == R"({"order_id":1,"type":"ack"})");
    router.shutdown_all();
}

TEST_CASE("05 a crossing order delivers a fill line asynchronously", "[connection-handler]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestServer server(router, sink, 1);

    asio::io_context client_io;
    TestClient client(client_io, server.port());

    client.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"sell","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(client.read_line() == R"({"order_id":1,"type":"ack"})");

    client.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(client.read_line() == R"({"order_id":2,"type":"ack"})");
    // Both orders in this test belong to the same session (single client),
    // so it sees both fill views: the resting side's (order_id=1) is
    // published before the incoming side's (order_id=2) -- see
    // SymbolEngineActor::apply_fill.
    REQUIRE(client.read_line() ==
            R"({"counterparty_id":2,"order_id":1,"price":10000,"qty":5,"type":"fill"})");
    REQUIRE(client.read_line() ==
            R"({"counterparty_id":1,"order_id":2,"price":10000,"qty":5,"type":"fill"})");

    router.shutdown_all();
}
