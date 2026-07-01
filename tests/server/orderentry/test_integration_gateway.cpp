// End-to-end integration: a standalone ExchangeServer running all three
// transports at once -- TCP order entry, WebSocket market data, and the
// browser-facing WebSocket order-entry gateway -- driven from genuinely
// separate client connections. This is the proof that the gateway reaches the
// exact same OrderRouter/matching path as the TCP transport, that its effects
// are visible live on the market-data feed, and that own-order correlation
// (client_tag) round-trips.

#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>

#include "exchange/server/exchange_server.hpp"
#include "../support/test_tcp_client.hpp"

using namespace exchange::server;
using namespace exchange::server::test_support;

namespace {

std::string write_registry(const std::string& name, const std::vector<std::string>& symbols) {
    std::string path = "test_integration_gateway_registry_" + name + ".json";
    std::ofstream out(path);
    out << R"({"symbols":[)";
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (i > 0) out << ",";
        out << "\"" << symbols[i] << "\"";
    }
    out << "]}";
    return path;
}

class RunningExchangeServer {
public:
    explicit RunningExchangeServer(ExchangeServerConfig config) : server_(std::move(config)) {
        thread_ = std::thread([this] { server_.run(); });
    }
    ~RunningExchangeServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }
    unsigned short port() const { return server_.port(); }
    unsigned short market_data_port() const { return server_.market_data_port(); }
    unsigned short order_entry_ws_port() const { return server_.order_entry_ws_port(); }

private:
    ExchangeServer server_;
    std::thread thread_;
};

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

}  // namespace

TEST_CASE("01 an order submitted through the WS gateway is matched and visible on the market-data feed",
          "[gateway-integration]") {
    auto registry_path = write_registry("visible", {"ACME"});
    RunningExchangeServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 2});

    // A market-data subscriber, as a browser tab would be.
    boost::asio::io_context md_io;
    TestWsClient market_data(md_io, server.market_data_port());
    market_data.send(R"({"type":"subscribe","symbol":"ACME"})");
    REQUIRE(market_data.read().find(R"("type":"snapshot")") != std::string::npos);

    // A browser order-entry client rests a sell via the WS gateway.
    boost::asio::io_context oe_io;
    TestWsClient seller(oe_io, server.order_entry_ws_port());
    seller.send(
        R"({"type":"new_order","symbol":"ACME","side":"sell","order_type":"limit","price":10000,"qty":5,"client_tag":"sell-a"})");
    auto sell_ack = seller.read();
    REQUIRE(sell_ack.find(R"("type":"ack")") != std::string::npos);
    REQUIRE(sell_ack.find(R"("client_tag":"sell-a")") != std::string::npos);

    // The resting order shows up live on the market-data feed.
    auto resting_update = market_data.read();
    REQUIRE(resting_update.find(R"("type":"book_update")") != std::string::npos);
    REQUIRE(resting_update.find(R"("price":10000)") != std::string::npos);
    REQUIRE(resting_update.find(R"("qty":5)") != std::string::npos);

    // A second browser client crosses it; it gets an ack then a tagged fill.
    boost::asio::io_context oe_io2;
    TestWsClient buyer(oe_io2, server.order_entry_ws_port());
    buyer.send(
        R"({"type":"new_order","symbol":"ACME","side":"buy","order_type":"limit","price":10000,"qty":5,"client_tag":"buy-b"})");
    REQUIRE(buyer.read().find(R"("type":"ack")") != std::string::npos);
    auto fill = buyer.read();
    REQUIRE(fill.find(R"("type":"fill")") != std::string::npos);
    REQUIRE(fill.find(R"("qty":5)") != std::string::npos);
    REQUIRE(fill.find(R"("client_tag":"buy-b")") != std::string::npos);

    // The market-data subscriber sees the trade and the depleted-level update.
    auto trade = market_data.read();
    REQUIRE(trade.find(R"("type":"trade")") != std::string::npos);
    REQUIRE(trade.find(R"("price":10000)") != std::string::npos);
    auto depleted = market_data.read();
    REQUIRE(depleted.find(R"("type":"book_update")") != std::string::npos);
    REQUIRE(depleted.find(R"("qty":0)") != std::string::npos);
}

TEST_CASE("02 the WS gateway and the TCP transport reach the same book", "[gateway-integration]") {
    auto registry_path = write_registry("shared_router", {"ACME"});
    RunningExchangeServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 2});

    // Rest a sell over plain TCP (a script/bot), then cross it from the
    // browser gateway -- if they routed to different engines this would never
    // fill.
    asio::io_context tcp_io;
    TestTcpClient script(tcp_io, server.port());
    script.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"sell","price":10000,"qty":3,"order_type":"limit"})");
    REQUIRE(script.read_line().find("ack") != std::string::npos);

    boost::asio::io_context oe_io;
    TestWsClient browser(oe_io, server.order_entry_ws_port());
    browser.send(
        R"({"type":"new_order","symbol":"ACME","side":"buy","order_type":"limit","price":10000,"qty":3,"client_tag":"cross"})");
    REQUIRE(browser.read().find(R"("type":"ack")") != std::string::npos);
    auto fill = browser.read();
    REQUIRE(fill.find(R"("type":"fill")") != std::string::npos);
    REQUIRE(fill.find(R"("qty":3)") != std::string::npos);
    REQUIRE(fill.find(R"("client_tag":"cross")") != std::string::npos);

    // The resting TCP order also gets its fill notification, over TCP.
    REQUIRE(script.read_line().find("fill") != std::string::npos);
}

TEST_CASE("03 a subscriber on one symbol sees nothing from a gateway order on another",
          "[gateway-integration]") {
    auto registry_path = write_registry("isolation", {"A", "B"});
    RunningExchangeServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 2});

    boost::asio::io_context md_io;
    TestWsClient sub_a(md_io, server.market_data_port());
    sub_a.send(R"({"type":"subscribe","symbol":"A"})");
    REQUIRE(sub_a.read().find(R"("symbol":"A")") != std::string::npos);

    boost::asio::io_context oe_io;
    TestWsClient trader(oe_io, server.order_entry_ws_port());
    // Order on B: sub_a must not see it.
    trader.send(R"({"type":"new_order","symbol":"B","side":"buy","order_type":"limit","price":5000,"qty":1})");
    REQUIRE(trader.read().find(R"("type":"ack")") != std::string::npos);
    // Order on A: this is the only thing sub_a should see, and it must be next.
    trader.send(R"({"type":"new_order","symbol":"A","side":"buy","order_type":"limit","price":6000,"qty":1})");
    REQUIRE(trader.read().find(R"("type":"ack")") != std::string::npos);

    auto next = sub_a.read();
    REQUIRE(next.find(R"("symbol":"A")") != std::string::npos);
    REQUIRE(next.find(R"("price":6000)") != std::string::npos);
}
