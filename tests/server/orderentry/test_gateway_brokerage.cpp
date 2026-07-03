// Gateway brokerage specification (Phase 6c): authentication, short-sell
// prevention at submission, and account attribution of fills through the
// WebSocket order-entry gateway. Uses a real OrderEntryWsServer + OrderRouter +
// CustodyLedger, driven by real WebSocket clients.

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/margin_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/orderentry/brokerage_context.hpp"
#include "exchange/server/orderentry/order_entry_server.hpp"
#include "exchange/server/outbound_sink.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::orderentry;
using json = nlohmann::json;

namespace {

constexpr custody::Cents kStart = 1'000'000;

class MapOracle : public custody::PriceOracle {
public:
    void set(const custody::Symbol& s, Price p) { prices_[s] = p; }
    Price last_price(const custody::Symbol& s) const override {
        auto it = prices_.find(s);
        return it == prices_.end() ? 0 : it->second;
    }

private:
    std::unordered_map<custody::Symbol, Price> prices_;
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

class RunningServer {
public:
    RunningServer(OrderRouter& router, OutboundSink& sink, std::atomic<SessionId>& counter,
                  BrokerageContext* brokerage)
        : server_(OrderEntryWsServerConfig{0, 2}, router, sink, counter, brokerage) {
        thread_ = std::thread([this] { server_.run(); });
    }
    ~RunningServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }
    unsigned short port() const { return server_.port(); }

private:
    OrderEntryWsServer server_;
    std::thread thread_;
};

std::string new_order(const std::string& symbol, const std::string& side, Price price, Qty qty) {
    return json{{"type", "new_order"},
                {"symbol", symbol},
                {"side", side},
                {"order_type", "limit"},
                {"price", price},
                {"qty", qty}}
        .dump();
}

// Poll a predicate up to ~2s -- fills reach the ledger asynchronously via the
// actor thread and the connection strand.
template <typename Pred>
bool wait_until(Pred pred) {
    for (int i = 0; i < 200; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

struct Harness {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    custody::NullStore store;
    custody::CustodyLedger ledger{store};
    custody::AccountRegistry registry{store, ledger, kStart};
    MapOracle oracle;
    custody::MarginEngine margin_engine{ledger, oracle, custody::MarginConfig{}};
    std::string liquidator_token{"liquidator-secret"};
    OrderRouter router{SymbolRegistry{{"ALPHA"}}, sink, market_data};
    BrokerageContext ctx{&registry, &ledger, &oracle, nullptr};
};

}  // namespace

TEST_CASE("01 signup returns a welcome with an account id and starting cash", "[gateway-brokerage]") {
    Harness h;
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io;
    TestWsClient client(io, server.port());
    client.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
    json welcome = client.read();

    REQUIRE(welcome["type"] == "welcome");
    REQUIRE(welcome["starting_cash"] == kStart);
    REQUIRE(welcome["account_id"].get<custody::AccountId>() != custody::NO_ACCOUNT);
    REQUIRE(welcome.contains("token"));

    h.router.shutdown_all();
}

TEST_CASE("02 an order before authentication is rejected", "[gateway-brokerage]") {
    Harness h;
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io;
    TestWsClient client(io, server.port());
    client.send(new_order("ALPHA", "buy", 10000, 5));
    json reply = client.read();

    REQUIRE(reply["type"] == "reject");
    REQUIRE(reply["reason"] == "not_authenticated");

    h.router.shutdown_all();
}

TEST_CASE("03 a short sell beyond holdings is rejected and never routed", "[gateway-brokerage]") {
    Harness h;
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io;
    TestWsClient client(io, server.port());
    client.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
    (void)client.read();  // welcome

    client.send(new_order("ALPHA", "sell", 10000, 5));  // holds 0 shares
    json reply = client.read();

    REQUIRE(reply["type"] == "reject");
    REQUIRE(reply["reason"] == "insufficient_shares");

    h.router.shutdown_all();
}

TEST_CASE("04 a browser buy is attributed to cash and position, and integrity holds",
          "[gateway-brokerage]") {
    Harness h;
    h.oracle.set("ALPHA", 10000);
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io_b, io_a;
    TestWsClient bob(io_b, server.port());
    TestWsClient alice(io_a, server.port());

    // Bob signs up, is granted 100 shares (stands in for a prior holding), and
    // rests a sell for 10.
    bob.send(json{{"type", "signup"}, {"broker_name", "bob"}}.dump());
    auto bob_id = bob.read()["account_id"].get<custody::AccountId>();
    h.ledger.issue_shares(bob_id, "ALPHA", 100);
    bob.send(new_order("ALPHA", "sell", 10000, 10));
    REQUIRE(bob.read()["type"] == "ack");

    // Alice signs up and buys 10 -- crosses Bob's resting sell.
    alice.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
    auto alice_id = alice.read()["account_id"].get<custody::AccountId>();
    alice.send(new_order("ALPHA", "buy", 10000, 10));
    REQUIRE(alice.read()["type"] == "ack");
    REQUIRE(alice.read()["type"] == "fill");

    // Both sides land in the ledger (async): alice +10 @10000, bob -10 @10000.
    REQUIRE(wait_until([&] {
        return h.ledger.position(alice_id, "ALPHA") == 10 && h.ledger.position(bob_id, "ALPHA") == 90;
    }));
    REQUIRE(h.ledger.cash(alice_id) == kStart - 100'000);
    REQUIRE(h.ledger.cash(bob_id) == kStart + 100'000);

    // The auto-pushed portfolio (after the fill) reflects alice's new state.
    json portfolio = alice.read();
    REQUIRE(portfolio["type"] == "portfolio");
    REQUIRE(portfolio["cash"] == kStart - 100'000);
    REQUIRE(portfolio["net_worth"]["total"] == kStart);  // cash + 10*10000
    REQUIRE(portfolio["positions"].size() == 1);
    REQUIRE(portfolio["positions"][0]["symbol"] == "ALPHA");
    REQUIRE(portfolio["positions"][0]["qty"] == 10);

    // Integrity: issued(100) == house(0) + brokers(bob 90 + alice 10).
    alice.send(json{{"type", "integrity_check"}, {"symbol", "ALPHA"}}.dump());
    json report = alice.read();
    REQUIRE(report["type"] == "integrity_report");
    REQUIRE(report["balanced"] == true);
    REQUIRE(report["issued"] == 100);

    h.router.shutdown_all();
}

TEST_CASE("06 a non-liquidator session using on_behalf_of is rejected outright", "[gateway-brokerage]") {
    Harness h;
    h.ctx.liquidator_token = &h.liquidator_token;
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io;
    TestWsClient client(io, server.port());
    client.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
    (void)client.read();  // welcome

    client.send(json{{"type", "new_order"},
                     {"symbol", "ALPHA"},
                     {"side", "buy"},
                     {"order_type", "limit"},
                     {"price", 100},
                     {"qty", 1},
                     {"on_behalf_of", 999}}
                    .dump());
    json reply = client.read();

    REQUIRE(reply["type"] == "reject");
    REQUIRE(reply["reason"] == "unauthorized_on_behalf_of");

    h.router.shutdown_all();
}

TEST_CASE("07 the liquidator authenticates with its reserved token and attributes fills "
          "to the target account, never itself",
          "[gateway-brokerage]") {
    Harness h;
    h.ctx.liquidator_token = &h.liquidator_token;
    h.oracle.set("ALPHA", 100);
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io_a;
    TestWsClient alice(io_a, server.port());
    alice.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
    auto alice_id = alice.read()["account_id"].get<custody::AccountId>();

    // A resting house sell for the liquidator's buy to cross.
    h.ledger.issue_shares(custody::HOUSE_ACCOUNT, "ALPHA", 100);
    auto [res, house_order_id] =
        h.router.route_new_order("ALPHA", OrderRequest{Side::Sell, OrderType::Limit, 100, 10}, /*house session*/ 999);
    REQUIRE(res == RouteResult::Routed);
    (void)house_order_id;

    boost::asio::io_context io_l;
    TestWsClient liquidator(io_l, server.port());
    liquidator.send(
        json{{"type", "authenticate"}, {"account_id", custody::LIQUIDATOR_ACCOUNT}, {"token", h.liquidator_token}}
            .dump());
    json welcome = liquidator.read();
    REQUIRE(welcome["type"] == "welcome");
    REQUIRE(welcome["account_id"] == custody::LIQUIDATOR_ACCOUNT);

    liquidator.send(json{{"type", "new_order"},
                         {"symbol", "ALPHA"},
                         {"side", "buy"},
                         {"order_type", "limit"},
                         {"price", 100},
                         {"qty", 10},
                         {"on_behalf_of", alice_id}}
                        .dump());
    REQUIRE(liquidator.read()["type"] == "ack");
    REQUIRE(liquidator.read()["type"] == "fill");

    REQUIRE(wait_until([&] { return h.ledger.position(alice_id, "ALPHA") == 10; }));
    REQUIRE(h.ledger.position(custody::LIQUIDATOR_ACCOUNT, "ALPHA") == 0);  // never itself
    REQUIRE(h.ledger.cash(custody::LIQUIDATOR_ACCOUNT) == 0);

    h.router.shutdown_all();
}

TEST_CASE("08 authenticating as the liquidator with the wrong token fails", "[gateway-brokerage]") {
    Harness h;
    h.ctx.liquidator_token = &h.liquidator_token;
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io;
    TestWsClient client(io, server.port());
    client.send(
        json{{"type", "authenticate"}, {"account_id", custody::LIQUIDATOR_ACCOUNT}, {"token", "wrong"}}.dump());
    json reply = client.read();

    REQUIRE(reply["type"] == "reject");
    REQUIRE(reply["reason"] == "authentication_failed");

    h.router.shutdown_all();
}

TEST_CASE("09 an insolvent account's new orders are refused", "[gateway-brokerage]") {
    Harness h;
    h.ctx.margin_engine = &h.margin_engine;
    std::atomic<SessionId> counter{0};
    RunningServer server(h.router, h.sink, counter, &h.ctx);

    boost::asio::io_context io;
    TestWsClient client(io, server.port());
    client.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
    auto alice_id = client.read()["account_id"].get<custody::AccountId>();
    h.margin_engine.mark_insolvent(alice_id);

    client.send(new_order("ALPHA", "buy", 100, 1));
    json reply = client.read();

    REQUIRE(reply["type"] == "reject");
    REQUIRE(reply["reason"] == "account_insolvent");

    h.router.shutdown_all();
}

TEST_CASE("05 a frozen market rejects new orders", "[gateway-brokerage]") {
    RecordingOutboundSink sink;
    marketdata::MarketDataPublisher market_data;
    custody::NullStore store;
    custody::CustodyLedger ledger(store);
    custody::AccountRegistry registry(store, ledger, kStart);
    MapOracle oracle;
    OrderRouter router(SymbolRegistry{{"ALPHA"}}, sink, market_data);
    std::atomic<bool> frozen{false};
    BrokerageContext ctx{&registry, &ledger, &oracle, &frozen};

    std::atomic<SessionId> counter{0};
    RunningServer server(router, sink, counter, &ctx);

    boost::asio::io_context io;
    TestWsClient client(io, server.port());
    client.send(json{{"type", "signup"}, {"broker_name", "alice"}}.dump());
    (void)client.read();  // welcome

    frozen.store(true);
    client.send(new_order("ALPHA", "buy", 10000, 1));
    json reply = client.read();
    REQUIRE(reply["type"] == "reject");
    REQUIRE(reply["reason"] == "market_frozen");

    router.shutdown_all();
}
