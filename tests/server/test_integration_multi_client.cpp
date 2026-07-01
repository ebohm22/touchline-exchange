// ExchangeServer specification. This is the capstone: a genuinely standalone
// server object, reachable from separate client connections -- multi-client,
// multi-symbol correctness and a correctness-only load smoke test, not a
// performance benchmark.

#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/exchange_server.hpp"
#include "support/test_tcp_client.hpp"

using namespace exchange::server;
using namespace exchange::server::test_support;

namespace {

std::string write_registry(const std::string& name, const std::vector<std::string>& symbols) {
    std::string path = "test_integration_registry_" + name + ".json";
    std::ofstream out(path);
    out << R"({"symbols":[)";
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (i > 0) out << ",";
        out << "\"" << symbols[i] << "\"";
    }
    out << "]}";
    return path;
}

// Runs an ExchangeServer's blocking run() on a background thread; stop()
// (called in the destructor unless already called) unblocks it and joins.
class RunningServer {
public:
    explicit RunningServer(ExchangeServerConfig config) : server_(std::move(config)) {
        // The acceptor is bound and listening synchronously in
        // ExchangeServer's constructor (above), so the OS will queue
        // incoming connections even before run()'s accept loop starts
        // processing them on the background thread.
        thread_ = std::thread([this] { server_.run(); });
    }

    ~RunningServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }

    unsigned short port() const { return server_.port(); }

private:
    ExchangeServer server_;
    std::thread thread_;
};

}  // namespace

TEST_CASE("01 a client connects to a standalone server and gets an ack", "[exchange-server]") {
    auto registry_path = write_registry("basic", {"ACME"});
    RunningServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 1});

    asio::io_context client_io;
    TestTcpClient client(client_io, server.port());
    client.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");

    REQUIRE(client.read_line() == R"({"order_id":1,"type":"ack"})");
}

TEST_CASE("02 multiple clients on multiple symbols get correct, isolated fills", "[exchange-server]") {
    auto registry_path = write_registry("multi", {"ACME", "BETA"});
    RunningServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 2});

    asio::io_context io_a1, io_a2, io_b1, io_b2;
    TestTcpClient acme_seller(io_a1, server.port());
    TestTcpClient acme_buyer(io_a2, server.port());
    TestTcpClient beta_seller(io_b1, server.port());
    TestTcpClient beta_buyer(io_b2, server.port());

    acme_seller.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"sell","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(acme_seller.read_line() == R"({"order_id":1,"type":"ack"})");

    beta_seller.send_line(
        R"({"type":"new_order","symbol":"BETA","side":"sell","price":20000,"qty":3,"order_type":"limit"})");
    REQUIRE(beta_seller.read_line() == R"({"order_id":2,"type":"ack"})");

    acme_buyer.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(acme_buyer.read_line() == R"({"order_id":3,"type":"ack"})");
    REQUIRE(acme_buyer.read_line() ==
            R"({"counterparty_id":1,"order_id":3,"price":10000,"qty":5,"type":"fill"})");
    REQUIRE(acme_seller.read_line() ==
            R"({"counterparty_id":3,"order_id":1,"price":10000,"qty":5,"type":"fill"})");

    beta_buyer.send_line(
        R"({"type":"new_order","symbol":"BETA","side":"buy","price":20000,"qty":3,"order_type":"limit"})");
    REQUIRE(beta_buyer.read_line() == R"({"order_id":4,"type":"ack"})");
    REQUIRE(beta_buyer.read_line() ==
            R"({"counterparty_id":2,"order_id":4,"price":20000,"qty":3,"type":"fill"})");
    REQUIRE(beta_seller.read_line() ==
            R"({"counterparty_id":4,"order_id":2,"price":20000,"qty":3,"type":"fill"})");
}

TEST_CASE("03 a malformed message from one client cannot disrupt another client's session",
          "[exchange-server]") {
    auto registry_path = write_registry("isolation", {"ACME"});
    RunningServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 1});

    asio::io_context io1, io2;
    TestTcpClient bad_client(io1, server.port());
    TestTcpClient good_client(io2, server.port());

    bad_client.send_line("garbage not json");
    REQUIRE(bad_client.read_line().find(R"("type":"reject")") != std::string::npos);

    good_client.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(good_client.read_line() == R"({"order_id":1,"type":"ack"})");
}

TEST_CASE("04 load smoke: many rapid orders to one symbol are all acked, no crash", "[exchange-server]") {
    constexpr int kOrders = 2000;
    auto registry_path = write_registry("load", {"ACME"});
    RunningServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 2});

    asio::io_context client_io;
    TestTcpClient client(client_io, server.port());

    // Reading concurrently with writing is required here, not optional: with
    // 2000 messages in flight, writing them all before reading any response
    // back risks a classic TCP flow-control deadlock -- the server's outbound
    // acks fill the socket buffer while this client is still blocked writing
    // orders, and neither side is draining the other.
    std::vector<std::string> received;
    std::thread reader([&] {
        for (int i = 0; i < kOrders; ++i) {
            received.push_back(client.read_line());
        }
    });

    // Distinct prices so nothing crosses -- every order simply rests, so the
    // only possible response per order is exactly one ack.
    for (int i = 0; i < kOrders; ++i) {
        client.send_line(R"({"type":"new_order","symbol":"ACME","side":"buy","price":)" +
                          std::to_string(10000 + i) + R"(,"qty":1,"order_type":"limit"})");
    }
    reader.join();

    REQUIRE(received.size() == static_cast<std::size_t>(kOrders));
    for (auto& line : received) {
        REQUIRE(line.find(R"("type":"ack")") != std::string::npos);
    }
}
