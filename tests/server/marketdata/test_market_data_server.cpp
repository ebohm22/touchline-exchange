// MarketDataServer specification: the WebSocket accept loop + thread pool,
// separate from ExchangeServer's order-entry stack. Full end-to-end
// multi-subscriber/multi-symbol/slow-subscriber scenarios are covered by the
// ExchangeServer capstone integration test, once both transports are wired
// together.

#include <string>
#include <thread>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>

#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/marketdata/market_data_server.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/outbound_sink.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::marketdata;

namespace {

OrderRequest lim(Side s, Price p, Qty q) { return OrderRequest{s, OrderType::Limit, p, q}; }

// A tiny synchronous WebSocket test client, plain type-erased executor is
// fine here since the client never touches MarketDataServer's strand/executor
// machinery.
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

// Runs a MarketDataServer's blocking run() on a background thread.
class RunningMarketDataServer {
public:
    explicit RunningMarketDataServer(MarketDataServerConfig config, OrderRouter& router,
                                      MarketDataPublisher& publisher)
        : server_(std::move(config), router, publisher) {
        thread_ = std::thread([this] { server_.run(); });
    }

    ~RunningMarketDataServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }

    unsigned short port() const { return server_.port(); }

private:
    MarketDataServer server_;
    std::thread thread_;
};

}  // namespace

TEST_CASE("01 a client connects and subscribes, gets a snapshot", "[market-data-server]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);
    RunningMarketDataServer server(MarketDataServerConfig{0, 1, 500}, router, market_data);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"({"type":"subscribe","symbol":"ACME"})");

    REQUIRE(client.read().find(R"("type":"snapshot")") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("02 multiple concurrent connections each get independent, isolated sessions",
          "[market-data-server]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME", "BETA"}}, sink, market_data);
    RunningMarketDataServer server(MarketDataServerConfig{0, 2, 500}, router, market_data);

    boost::asio::io_context io_a, io_b;
    TestWsClient client_a(io_a, server.port());
    TestWsClient client_b(io_b, server.port());

    client_a.send(R"({"type":"subscribe","symbol":"ACME"})");
    client_b.send(R"({"type":"subscribe","symbol":"BETA"})");
    REQUIRE(client_a.read().find(R"("symbol":"ACME")") != std::string::npos);
    REQUIRE(client_b.read().find(R"("symbol":"BETA")") != std::string::npos);

    router.route_new_order("ACME", lim(Side::Buy, 10000, 5), 999);
    auto acme_update = client_a.read();
    REQUIRE(acme_update.find(R"("symbol":"ACME")") != std::string::npos);
    REQUIRE(acme_update.find(R"("type":"book_update")") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("03 the server shuts down cleanly with an active connection", "[market-data-server]") {
    RecordingOutboundSink sink;
    MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ACME"}}, sink, market_data);

    {
        RunningMarketDataServer server(MarketDataServerConfig{0, 2, 500}, router, market_data);
        boost::asio::io_context client_io;
        TestWsClient client(client_io, server.port());
        client.send(R"({"type":"subscribe","symbol":"ACME"})");
        REQUIRE(client.read().find(R"("type":"snapshot")") != std::string::npos);
        // server destructs here -- must not hang.
    }

    router.shutdown_all();
    SUCCEED("server destructed without hanging");
}
