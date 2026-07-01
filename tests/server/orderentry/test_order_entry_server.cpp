// OrderEntryWsServer specification: the WebSocket accept loop + thread pool
// for the browser-facing order-entry gateway, separate from the market-data
// and TCP stacks. Full three-transport scenarios live in the integration test.

#include <atomic>
#include <string>
#include <thread>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>

#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/orderentry/order_entry_server.hpp"
#include "exchange/server/outbound_sink.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::orderentry;

namespace {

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

class RunningOrderEntryWsServer {
public:
    RunningOrderEntryWsServer(OrderEntryWsServerConfig config, OrderRouter& router, OutboundSink& sink,
                              std::atomic<SessionId>& counter)
        : server_(std::move(config), router, sink, counter) {
        thread_ = std::thread([this] { server_.run(); });
    }
    ~RunningOrderEntryWsServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }
    unsigned short port() const { return server_.port(); }

private:
    OrderEntryWsServer server_;
    std::thread thread_;
};

}  // namespace

TEST_CASE("01 a client connects and submits an order, gets an ack", "[order-entry-server]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    std::atomic<SessionId> counter{0};
    RunningOrderEntryWsServer server(OrderEntryWsServerConfig{0, 1}, router, sink, counter);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5})");
    REQUIRE(client.read().find(R"("type":"ack")") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("02 two connections get distinct session ids from the shared counter", "[order-entry-server]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    // Start the counter partway to model the TCP acceptor having already
    // handed out ids -- the gateway must continue the same sequence, never
    // restart at 0 (which would collide on sink_).
    std::atomic<SessionId> counter{5};
    RunningOrderEntryWsServer server(OrderEntryWsServerConfig{0, 2}, router, sink, counter);

    boost::asio::io_context io_a, io_b;
    TestWsClient a(io_a, server.port());
    TestWsClient b(io_b, server.port());
    a.send(R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":1})");
    b.send(R"({"type":"new_order","symbol":"ALPHA","side":"sell","order_type":"limit","price":20000,"qty":1})");
    // Each resting order gets its own contiguous router id; both acks arrive
    // on their own connection, proving neither session shadowed the other.
    REQUIRE(a.read().find(R"("type":"ack")") != std::string::npos);
    REQUIRE(b.read().find(R"("type":"ack")") != std::string::npos);
    // The shared counter advanced by exactly two connections.
    REQUIRE(counter.load() == 7);

    router.shutdown_all();
}

TEST_CASE("03 the server shuts down cleanly with an active connection", "[order-entry-server]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    std::atomic<SessionId> counter{0};

    {
        RunningOrderEntryWsServer server(OrderEntryWsServerConfig{0, 2}, router, sink, counter);
        boost::asio::io_context client_io;
        TestWsClient client(client_io, server.port());
        client.send(
            R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5})");
        REQUIRE(client.read().find(R"("type":"ack")") != std::string::npos);
        // server destructs here -- must not hang.
    }

    router.shutdown_all();
    SUCCEED("server destructed without hanging");
}
