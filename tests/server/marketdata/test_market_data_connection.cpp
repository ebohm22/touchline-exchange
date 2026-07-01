// MarketDataConnection specification. Tested through a minimal harness (a
// raw io_context + acceptor + one MarketDataConnection) rather than the full
// ExchangeServer -- that full integration, including the slow-subscriber
// disconnect policy, is covered separately.
//
// Unlike order entry's ConnectionHandler, WebSocket framing already gives
// message boundaries -- no manual line-splitting is exercised here.

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>

#include "exchange/server/marketdata/market_data_codec.hpp"
#include "exchange/server/marketdata/market_data_connection.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::marketdata;

namespace {

OrderRequest lim(Side s, Price p, Qty q) { return OrderRequest{s, OrderType::Limit, p, q}; }

// A tiny synchronous WebSocket test client. Test-only -- never linked into
// the server binary.
class TestWsClient {
public:
    TestWsClient(boost::asio::io_context& io, unsigned short port) : ws_(io) {
        ws_.next_layer().connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));
        ws_.handshake("localhost", "/");
    }

    void send(const std::string& json) { ws_.write(boost::asio::buffer(json)); }

    std::string read() {
        boost::beast::flat_buffer buffer;
        ws_.read(buffer);
        return boost::beast::buffers_to_string(buffer.data());
    }

private:
    boost::beast::websocket::stream<boost::asio::ip::tcp::socket> ws_;
};

// Runs an io_context that accepts exactly one WebSocket connection and hands
// it to a MarketDataConnection wired to the given router/publisher. Uses the
// same concrete (non-type-erased) executor as MarketDataConnection itself
// -- see WsExecutor's doc comment for why any_io_executor can't be used here.
class TestWsServer {
public:
    TestWsServer(OrderRouter& router, MarketDataPublisher& publisher, SessionId session_id,
                 std::size_t capacity = 500)
        : work_guard_(boost::asio::make_work_guard(io_)),
          acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0)) {
        acceptor_.async_accept(
            [this, &router, &publisher, session_id, capacity](boost::beast::error_code ec, WsTcpSocket socket) {
                if (ec) return;
                handler_ = std::make_shared<MarketDataConnection>(
                    boost::beast::websocket::stream<WsTcpStream>(std::move(socket)), router, publisher,
                    session_id, capacity);
                handler_->start();
            });
        thread_ = std::thread([this] { io_.run(); });
    }

    ~TestWsServer() {
        if (handler_) {
            std::promise<void> closed;
            auto future = closed.get_future();
            handler_->shutdown([&closed] { closed.set_value(); });
            future.wait();
        }
        io_.stop();
        if (thread_.joinable()) thread_.join();
    }

    unsigned short port() const { return acceptor_.local_endpoint().port(); }

private:
    boost::asio::io_context io_;
    // Keeps io_.run() alive even when there's momentarily no outstanding
    // accept/read/write work -- otherwise run() can return on its own "out
    // of work" between accepting the one connection and shutdown()'s close
    // task being posted, and that task would never be serviced by any
    // thread (the same race documented on ExchangeServer's work_guard_).
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
    WsAcceptor acceptor_;
    std::shared_ptr<MarketDataConnection> handler_;
    std::thread thread_;
};

}  // namespace

TEST_CASE("01 subscribing to a known symbol delivers a snapshot", "[market-data-connection]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestWsServer server(router, market_data, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"({"type":"subscribe","symbol":"ACME","depth":10})");

    REQUIRE(client.read() == R"({"asks":[],"bids":[],"sequence":0,"symbol":"ACME","type":"snapshot"})");
}

TEST_CASE("02 a live event after subscribing arrives right after the snapshot", "[market-data-connection]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestWsServer server(router, market_data, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"({"type":"subscribe","symbol":"ACME","depth":10})");
    REQUIRE(client.read().find(R"("type":"snapshot")") != std::string::npos);

    router.route_new_order("ACME", lim(Side::Buy, 10000, 5), 2);

    auto live = client.read();
    REQUIRE(live.find(R"("type":"book_update")") != std::string::npos);
    REQUIRE(live.find(R"("sequence":1)") != std::string::npos);
}

TEST_CASE("03 a malformed request gets an error, the connection stays usable", "[market-data-connection]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestWsServer server(router, market_data, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"(not json at all)");
    REQUIRE(client.read().find(R"("type":"error")") != std::string::npos);

    client.send(R"({"type":"subscribe","symbol":"ACME"})");
    REQUIRE(client.read().find(R"("type":"snapshot")") != std::string::npos);
}

TEST_CASE("04 subscribing to an unknown symbol gets an error", "[market-data-connection]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    TestWsServer server(router, market_data, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"({"type":"subscribe","symbol":"NOPE"})");

    REQUIRE(client.read().find(R"("type":"error")") != std::string::npos);
}

TEST_CASE("05 unsubscribe stops further delivery for that symbol", "[market-data-connection]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME", "BETA"}}, sink, market_data);
    TestWsServer server(router, market_data, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"({"type":"subscribe","symbol":"ACME"})");
    REQUIRE(client.read().find(R"("type":"snapshot")") != std::string::npos);

    client.send(R"({"type":"unsubscribe","symbol":"ACME"})");

    // The unsubscribe travels client -> socket -> server read loop -> ACME's
    // actor queue; the trade below is injected directly into that same
    // queue from this test thread, racing the unsubscribe's arrival unless
    // we give it a moment to land first (matches this codebase's existing
    // convention for thread-interleaving assurance in tests, e.g.
    // test_thread_safe_queue.cpp).
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Trade on ACME -- nothing should arrive for it. Confirm the connection
    // is still alive by subscribing to BETA and checking that its snapshot
    // is the very next message (not a stray ACME event).
    router.route_new_order("ACME", lim(Side::Buy, 10000, 5), 2);
    client.send(R"({"type":"subscribe","symbol":"BETA"})");

    auto next = client.read();
    REQUIRE(next.find(R"("symbol":"BETA")") != std::string::npos);
    REQUIRE(next.find(R"("type":"snapshot")") != std::string::npos);
}
