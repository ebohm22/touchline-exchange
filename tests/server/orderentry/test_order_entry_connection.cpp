// OrderEntryWsConnection specification. Tested through a minimal harness (a
// raw io_context + acceptor + one OrderEntryWsConnection wired to a real
// OrderRouter/OutboundSink) rather than the full ExchangeServer -- the full
// three-transport integration is covered separately.
//
// This is the browser-facing twin of test_connection_handler.cpp: same
// OrderRouter, same OutboundSink, same ack/fill/reject semantics -- only the
// transport (WebSocket) and the added client_tag echo differ.

#include <future>
#include <memory>
#include <string>
#include <thread>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>

#include "exchange/server/order_router.hpp"
#include "exchange/server/orderentry/order_entry_connection.hpp"
#include "exchange/server/outbound_sink.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::orderentry;

namespace {

// A tiny synchronous WebSocket test client. Test-only.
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

// Accepts exactly one WebSocket connection and hands it to an
// OrderEntryWsConnection wired to the given router/sink. Uses the same
// concrete executor OrderEntryWsConnection itself uses (see WsExecutor).
class TestWsServer {
public:
    TestWsServer(OrderRouter& router, OutboundSink& sink, SessionId session_id)
        : work_guard_(boost::asio::make_work_guard(io_)),
          acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0)) {
        acceptor_.async_accept([this, &router, &sink, session_id](boost::beast::error_code ec, WsTcpSocket socket) {
            if (ec) return;
            handler_ = std::make_shared<OrderEntryWsConnection>(
                boost::beast::websocket::stream<WsTcpStream>(std::move(socket)), router, sink, session_id);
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
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
    WsAcceptor acceptor_;
    std::shared_ptr<OrderEntryWsConnection> handler_;
    std::thread thread_;
};

}  // namespace

TEST_CASE("01 a resting new_order gets an ack carrying its assigned order id", "[order-entry-connection]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    TestWsServer server(router, sink, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5})");

    auto ack = client.read();
    REQUIRE(ack.find(R"("type":"ack")") != std::string::npos);
    REQUIRE(ack.find(R"("order_id":1)") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("02 the ack echoes the client_tag the order was submitted with", "[order-entry-connection]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    TestWsServer server(router, sink, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(
        R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5,"client_tag":"form-7"})");

    auto ack = client.read();
    REQUIRE(ack.find(R"("type":"ack")") != std::string::npos);
    REQUIRE(ack.find(R"("client_tag":"form-7")") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("03 a crossing order produces an ack then a tagged fill", "[order-entry-connection]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    TestWsServer server(router, sink, 1);

    // Rest a sell directly through the router (a different session), then the
    // WS client's buy crosses it.
    auto [res, resting_id] = router.route_new_order(
        "ALPHA", OrderRequest{Side::Sell, OrderType::Limit, 10000, 5}, 999);
    REQUIRE(res == RouteResult::Routed);
    (void)resting_id;

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(
        R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5,"client_tag":"buy-1"})");

    REQUIRE(client.read().find(R"("type":"ack")") != std::string::npos);
    auto fill = client.read();
    REQUIRE(fill.find(R"("type":"fill")") != std::string::npos);
    REQUIRE(fill.find(R"("price":10000)") != std::string::npos);
    REQUIRE(fill.find(R"("qty":5)") != std::string::npos);
    REQUIRE(fill.find(R"("client_tag":"buy-1")") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("04 a new_order for an unknown symbol is rejected, tag echoed", "[order-entry-connection]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    TestWsServer server(router, sink, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send(
        R"({"type":"new_order","symbol":"NOPE","side":"buy","order_type":"limit","price":1,"qty":1,"client_tag":"t"})");

    auto reject = client.read();
    REQUIRE(reject.find(R"("type":"reject")") != std::string::npos);
    REQUIRE(reject.find(R"("reason":"unknown_symbol")") != std::string::npos);
    REQUIRE(reject.find(R"("client_tag":"t")") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("05 a malformed frame gets a reject and the connection stays usable", "[order-entry-connection]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    TestWsServer server(router, sink, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    client.send("not json at all");
    REQUIRE(client.read().find(R"("type":"reject")") != std::string::npos);

    client.send(R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5})");
    REQUIRE(client.read().find(R"("type":"ack")") != std::string::npos);

    router.shutdown_all();
}

TEST_CASE("06 a semantically invalid order is rejected by the engine", "[order-entry-connection]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    TestWsServer server(router, sink, 1);

    boost::asio::io_context client_io;
    TestWsClient client(client_io, server.port());
    // qty 0 is a shape-valid integer, so protocol parsing accepts it; the
    // engine is the one that rejects it (invalid_qty).
    client.send(R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":0})");

    auto reject = client.read();
    REQUIRE(reject.find(R"("type":"reject")") != std::string::npos);
    REQUIRE(reject.find(R"("reason":"invalid_qty")") != std::string::npos);

    router.shutdown_all();
}
