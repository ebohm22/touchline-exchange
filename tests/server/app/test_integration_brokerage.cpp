// Phase 6 capstone: one end-to-end flow over the real Application --
// WebSocket gateway + engine + house + dividend scheduler (injected clock) --
// proving the whole definition of done: signup + starting cash, buying from the
// house with auto-pushed portfolios, short-sell rejection, a full gameweek
// lock/payout cycle with floored dividends, the net-worth leaderboard, the
// standing integrity invariant, season freeze, and relegation cash-out. It also
// implicitly asserts the engine and public feed were never changed (this layer is
// purely a client of them).

#include <atomic>
#include <chrono>
#include <cstdint>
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

constexpr Cents kStart = 1'000'000;

class TestWsClient {
public:
    TestWsClient(boost::asio::io_context& io, unsigned short port) : ws_(io) {
        ws_.next_layer().connect(
            boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));
        ws_.handshake("localhost", "/");
    }
    void send(const json& msg) { ws_.write(boost::asio::buffer(msg.dump())); }
    json recv() {
        boost::beast::flat_buffer buffer;
        ws_.read(buffer);
        return json::parse(boost::beast::buffers_to_string(buffer.data()));
    }

private:
    boost::beast::websocket::stream<boost::asio::ip::tcp::socket> ws_;
};

json buy(const std::string& symbol, Price price, Qty qty) {
    return json{{"type", "new_order"}, {"symbol", symbol}, {"side", "buy"},
                {"order_type", "limit"}, {"price", price}, {"qty", qty}};
}
json sell(const std::string& symbol, Price price, Qty qty) {
    return json{{"type", "new_order"}, {"symbol", symbol}, {"side", "sell"},
                {"order_type", "limit"}, {"price", price}, {"qty", qty}};
}

template <typename Pred>
bool wait_until(Pred pred) {
    for (int i = 0; i < 300; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

}  // namespace

TEST_CASE("01 full brokerage lifecycle end to end", "[capstone]") {
    // Two clubs, each 100 shares (capacity 5000 / 50) opening at 1000
    // (base 500 + 50 points * 10).
    ApplicationConfig cfg;
    cfg.server.io_thread_count = 2;
    cfg.clubs = {ClubConfig{"ARS", "Arsenal", 50, 5'000}, ClubConfig{"CHE", "Chelsea", 50, 5'000}};

    // Gameweek 1: ARS beat CHE 2-0 (ARS dividend 70/share; CHE floored to 0).
    StaticSeasonProvider season({Fixture{1, 1, "ARS", "CHE", 1'000'000}}, {MatchResult{1, 2, 0, true}});
    std::atomic<std::int64_t> now{0};

    Application app(std::move(cfg), season, [&now] { return now.load(); });
    std::thread server_thread([&] { app.server().run(); });
    const unsigned short port = app.server().order_entry_ws_port();

    boost::asio::io_context io_a, io_b;
    TestWsClient alice(io_a, port);
    TestWsClient bob(io_b, port);

    // --- signup: starting cash ---
    alice.send(json{{"type", "signup"}, {"broker_name", "alice"}});
    json alice_welcome = alice.recv();
    const auto alice_id = alice_welcome["account_id"].get<AccountId>();
    REQUIRE(alice_welcome["starting_cash"] == kStart);

    bob.send(json{{"type", "signup"}, {"broker_name", "bob"}});
    json bob_welcome = bob.recv();
    const auto bob_id = bob_welcome["account_id"].get<AccountId>();

    // --- buy from the house, with an auto-pushed portfolio ---
    alice.send(buy("ARS", 1'000, 10));  // fills against the house's resting IPO sell
    REQUIRE(alice.recv()["type"] == "ack");
    REQUIRE(alice.recv()["type"] == "fill");
    json portfolio = alice.recv();
    REQUIRE(portfolio["type"] == "portfolio");
    REQUIRE(portfolio["cash"] == kStart - 10'000);
    REQUIRE(portfolio["positions"].size() == 1);
    REQUIRE(portfolio["positions"][0]["symbol"] == "ARS");
    REQUIRE(portfolio["positions"][0]["qty"] == 10);

    bob.send(buy("CHE", 1'000, 10));
    REQUIRE(bob.recv()["type"] == "ack");
    REQUIRE(bob.recv()["type"] == "fill");
    REQUIRE(bob.recv()["type"] == "portfolio");

    REQUIRE(wait_until([&] {
        return app.ledger().position(alice_id, "ARS") == 10 && app.ledger().position(bob_id, "CHE") == 10;
    }));

    // --- short-sell rejected ---
    alice.send(sell("ARS", 1'000, 50));  // holds only 10
    json reject = alice.recv();
    REQUIRE(reject["type"] == "reject");
    REQUIRE(reject["reason"] == "insufficient_shares");

    // --- integrity holds across both symbols ---
    REQUIRE(app.ledger().integrity_check("ARS").balanced);
    REQUIRE(app.ledger().integrity_check("CHE").balanced);

    // --- gameweek cycle: lock (snapshot) then payout (dividends) ---
    const Cents alice_cash_pre = app.ledger().cash(alice_id);
    const Cents bob_cash_pre = app.ledger().cash(bob_id);

    now.store(1'000'000);  // past lock (996'400): record-date snapshot
    app.scheduler().tick();
    now.store(1'093'601);  // past payout (1'093'600): pay dividends
    app.scheduler().tick();

    // ARS won 2-0 -> 70/share on alice's 10 = 700. CHE lost -> 0 (floored).
    REQUIRE(app.ledger().cash(alice_id) == alice_cash_pre + 700);
    REQUIRE(app.ledger().cash(bob_id) == bob_cash_pre);

    // --- leaderboard, valued at last-traded prices ---
    alice.send(json{{"type", "get_leaderboard"}});
    json board = alice.recv();
    REQUIRE(board["type"] == "leaderboard");
    REQUIRE(board["rows"].size() == 2);
    REQUIRE(board["rows"][0]["broker_name"] == "alice");  // alice's dividend puts her ahead

    // --- season-end: freeze blocks new orders ---
    app.season_controller().freeze();
    alice.send(buy("ARS", 1'000, 1));
    json frozen = alice.recv();
    REQUIRE(frozen["type"] == "reject");
    REQUIRE(frozen["reason"] == "market_frozen");

    // --- relegation: CHE holders cashed out at the final traded price (1000) ---
    const Cents bob_cash_before_relegation = app.ledger().cash(bob_id);
    app.season_controller().settle_relegation({"CHE"}, app.price_cache());
    REQUIRE(app.ledger().position(bob_id, "CHE") == 0);
    REQUIRE(app.ledger().cash(bob_id) == bob_cash_before_relegation + 10 * 1'000);

    app.stop();
    server_thread.join();
}

TEST_CASE("02 with margin wired, a sell beyond holdings opens a real short",
          "[capstone]") {
    ApplicationConfig cfg;
    cfg.server.io_thread_count = 2;
    cfg.clubs = {ClubConfig{"ARS", "Arsenal", 50, 5'000}};
    cfg.margin = MarginConfig{};  // defaults: initial_buffer 0.5, cap 0.4, etc.

    StaticSeasonProvider season({}, {});
    std::atomic<std::int64_t> now{0};
    Application app(std::move(cfg), season, [&now] { return now.load(); });
    REQUIRE(app.margin_engine() != nullptr);
    std::thread server_thread([&] { app.server().run(); });
    const unsigned short port = app.server().order_entry_ws_port();

    boost::asio::io_context io;
    TestWsClient alice(io, port);
    alice.send(json{{"type", "signup"}, {"broker_name", "alice"}});
    const auto alice_id = alice.recv()["account_id"].get<AccountId>();

    // Alice holds nothing, sells 10 -- old behavior would reject
    // "insufficient_shares" outright; with margin wired, ample cash covers
    // the initial margin requirement and it opens a short instead. Nothing
    // crosses (the house's resting order is on the SAME side, a sell).
    alice.send(sell("ARS", 1'000, 10));
    json reply = alice.recv();
    REQUIRE(reply["type"] == "ack");
    REQUIRE(app.ledger().position(alice_id, "ARS") == 0);  // nothing filled yet
    REQUIRE(app.ledger().reserved(alice_id, "ARS") == 10);  // accepted and reserved as an opening short

    app.stop();
    server_thread.join();
}
