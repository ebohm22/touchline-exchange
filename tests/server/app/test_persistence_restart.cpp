// Persistence restart integration: a real Application (gateway +
// house + SQLite) takes a trade, is torn down, and is reconstructed from the same
// database -- accounts, cash, positions, and issuance survive, and the integrity
// invariant still holds.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <random>
#include <string>
#include <thread>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "exchange/app/application.hpp"
#include "exchange/custody/config.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/custody/types.hpp"

using namespace exchange;
using namespace exchange::custody;
using namespace exchange::server;
using namespace exchange::server::app;
using json = nlohmann::json;

namespace {

class TempDb {
public:
    TempDb() {
        std::random_device rd;
        path_ = (std::filesystem::temp_directory_path() /
                 ("mx_restart_" + std::to_string(rd()) + "_" + std::to_string(rd()) + ".db"))
                    .string();
        remove_all();
    }
    ~TempDb() { remove_all(); }
    const std::string& path() const { return path_; }

private:
    void remove_all() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        std::filesystem::remove(path_ + "-wal", ec);
        std::filesystem::remove(path_ + "-shm", ec);
    }
    std::string path_;
};

class TestWsClient {
public:
    TestWsClient(boost::asio::io_context& io, unsigned short port) : ws_(io) {
        ws_.next_layer().connect(
            boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));
        ws_.handshake("localhost", "/");
    }
    void send(const std::string& msg) { ws_.write(boost::asio::buffer(msg)); }
    json read() {
        boost::beast::flat_buffer buffer;
        ws_.read(buffer);
        return json::parse(boost::beast::buffers_to_string(buffer.data()));
    }

private:
    boost::beast::websocket::stream<boost::asio::ip::tcp::socket> ws_;
};

template <typename Pred>
bool wait_until(Pred pred) {
    for (int i = 0; i < 300; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

ApplicationConfig make_config(const std::string& db_path) {
    ApplicationConfig cfg;
    cfg.server.io_thread_count = 2;  // ports default to 0 (OS-assigned)
    cfg.db_path = db_path;
    cfg.clubs = {ClubConfig{"ALPHA", "Alpha FC", 50, 5'000}};  // total 100, open 1000
    return cfg;
}

}  // namespace

TEST_CASE("01 accounts, cash, positions and issuance survive a restart", "[persistence-restart]") {
    TempDb db;
    StaticSeasonProvider season({}, {});
    auto clock = [] { return std::int64_t{0}; };

    AccountId alice_id = 0;
    std::string alice_token;

    // --- first run: alice signs up and buys 10 ALPHA from the house ---
    {
        Application app(make_config(db.path()), season, clock);
        std::thread server_thread([&] { app.server().run(); });

        boost::asio::io_context io;
        TestWsClient client(io, app.server().order_entry_ws_port());
        client.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
        json welcome = client.read();
        alice_id = welcome["account_id"].get<AccountId>();
        alice_token = welcome["token"].get<std::string>();

        client.send(json{{"type", "new_order"},
                         {"symbol", "ALPHA"},
                         {"side", "buy"},
                         {"order_type", "limit"},
                         {"price", 1'000},
                         {"qty", 10}}
                        .dump());
        REQUIRE(client.read()["type"] == "ack");
        REQUIRE(client.read()["type"] == "fill");

        REQUIRE(wait_until([&] { return app.ledger().position(alice_id, "ALPHA") == 10; }));
        REQUIRE(app.ledger().cash(alice_id) == 1'000'000 - 10'000);

        app.stop();
        server_thread.join();
    }

    // --- restart: reconstruct from the same database ---
    {
        Application app(make_config(db.path()), season, clock);
        std::thread server_thread([&] { app.server().run(); });

        REQUIRE(app.ledger().position(alice_id, "ALPHA") == 10);
        REQUIRE(app.ledger().cash(alice_id) == 1'000'000 - 10'000);
        REQUIRE(app.ledger().position(HOUSE_ACCOUNT, "ALPHA") == 90);
        REQUIRE(app.ledger().integrity_check("ALPHA").balanced);
        // The account identity + credential survived too.
        REQUIRE(app.registry().authenticate(alice_id, alice_token));

        app.stop();
        server_thread.join();
    }
}
