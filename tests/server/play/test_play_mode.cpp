// Phase 13 end to end over REAL HTTP (plan 2.7): register/login/auth gates,
// static file serving, authenticated order flow into the same OrderRouter as
// the bots, human-owned pacing, and a full mini season played entirely
// through the web API -- the whole product path a browser exercises, minus
// the pixels. Drives HttpServer io threads + the GameweekController command
// queue + the orchestrator under load, so it doubles as the phase's tsan gate.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "exchange/auth/auth_service.hpp"
#include "exchange/server/web/http_server.hpp"
#include "exchange/sim/gameweek_controller.hpp"
#include "exchange/sim/play_service.hpp"
#include "exchange/sim/season_simulator.hpp"

using namespace exchange::custody;
using namespace exchange::sim;
using json = nlohmann::json;
namespace http = boost::beast::http;

namespace {

constexpr Cents kHumanCash = 200'000;

SeasonConfig play_config(std::uint64_t seed, std::size_t bots, std::uint32_t gameweeks) {
    SeasonConfig config;
    config.clubs = {
        ClubConfig{"AAA", "Alpha", 84, 50'000},   ClubConfig{"BBB", "Beta", 70, 40'000},
        ClubConfig{"CCC", "Gamma", 58, 35'000},   ClubConfig{"DDD", "Delta", 48, 30'000},
        ClubConfig{"EEE", "Epsilon", 36, 25'000}, ClubConfig{"FFF", "Zeta", 22, 20'000},
    };
    config.seed = seed;
    config.bot_count = bots;
    config.max_gameweeks = gameweeks;
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 2;
    config.io_threads = 2;
    config.listing.share_divisor = 200;
    return config;
}

struct HttpResult {
    unsigned status = 0;
    json body;
    std::string raw;
    std::string content_type;
};

// One synchronous HTTP/1.1 request on a fresh connection -- exactly what a
// browser's fetch() does at the wire level, minus connection reuse.
HttpResult request(unsigned short port, http::verb method, const std::string& target,
                   const std::string& token = "", const json& body = json()) {
    boost::asio::io_context io;
    boost::asio::ip::tcp::socket socket(io);
    socket.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));

    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "localhost");
    if (!token.empty()) req.set(http::field::authorization, "Bearer " + token);
    if (!body.is_null() && method == http::verb::post) {
        req.set(http::field::content_type, "application/json");
        req.body() = body.dump();
    }
    req.prepare_payload();
    http::write(socket, req);

    boost::beast::flat_buffer buffer;
    http::response<http::string_body> res;
    http::read(socket, buffer, res);

    HttpResult out;
    out.status = static_cast<unsigned>(res.result_int());
    out.raw = res.body();
    if (res.find(http::field::content_type) != res.end()) {
        out.content_type = std::string(res[http::field::content_type]);
    }
    out.body = json::parse(out.raw, nullptr, /*allow_exceptions=*/false);
    return out;
}

// The whole Phase 13 stack, wired exactly as season_play_main wires it.
struct PlayStack {
    explicit PlayStack(SeasonConfig config, const std::string& doc_root = "")
        : sim(std::move(config)), controller(sim, pace()), service(controller, auth) {
        exchange::server::web::HttpServerConfig web;
        web.port = 0;
        web.io_thread_count = 2;
        web.doc_root = doc_root;
        http_server = std::make_unique<exchange::server::web::HttpServer>(web, service);
        controller.start();
        http_thread = std::thread([this] { http_server->run(); });
        port = http_server->port();
    }

    ~PlayStack() {
        http_server->stop();
        if (http_thread.joinable()) http_thread.join();
        controller.stop();
    }

    static GameweekControllerConfig pace() {
        GameweekControllerConfig config;
        config.cadence_ms = 10;
        config.human_starting_cash = kHumanCash;
        return config;
    }

    SeasonSimulator sim;
    GameweekController controller;
    exchange::auth::AuthService auth;
    PlayService service;
    std::unique_ptr<exchange::server::web::HttpServer> http_server;
    std::thread http_thread;
    unsigned short port = 0;
};

}  // namespace

TEST_CASE("register, login, and the auth gates over real HTTP", "[play][http]") {
    // A tiny static bundle proves file serving without depending on web/.
    const auto doc_root = std::filesystem::temp_directory_path() / "exchange_play_http_test";
    std::filesystem::create_directories(doc_root);
    std::ofstream(doc_root / "play.html") << "<html>play</html>";

    PlayStack stack(play_config(/*seed=*/42, /*bots=*/3, /*gameweeks=*/1), doc_root.string());

    // Unauthenticated state/order attempts are refused outright.
    CHECK(request(stack.port, http::verb::get, "/api/state").status == 401);
    CHECK(request(stack.port, http::verb::post, "/api/order", "bogus-token",
                  json{{"symbol", "AAA"}, {"side", "buy"}, {"price", 100}, {"qty", 1}})
              .status == 401);

    // Register: account created, funded with exactly £2,000, token issued.
    const auto registered = request(stack.port, http::verb::post, "/api/register", "",
                                    json{{"username", "alice"}, {"password", "sesame99"}});
    REQUIRE(registered.status == 200);
    const std::string token = registered.body["token"].get<std::string>();
    REQUIRE_FALSE(token.empty());
    CHECK(registered.body["starting_cash"].get<Cents>() == kHumanCash);
    const auto account_id = registered.body["account_id"].get<AccountId>();
    CHECK(stack.sim.app().ledger().cash(account_id) == kHumanCash);
    // ... and the password reached storage only as an Argon2 hash.
    CHECK(stack.auth.stored_hash("alice").rfind("$argon2id$", 0) == 0);

    // Names are unique; bad credentials are rejected; good ones log in.
    CHECK(request(stack.port, http::verb::post, "/api/register", "",
                  json{{"username", "alice"}, {"password", "other999"}})
              .status == 409);
    CHECK(request(stack.port, http::verb::post, "/api/login", "",
                  json{{"username", "alice"}, {"password", "wrong"}})
              .status == 401);
    const auto login = request(stack.port, http::verb::post, "/api/login", "",
                               json{{"username", "alice"}, {"password", "sesame99"}});
    REQUIRE(login.status == 200);
    CHECK(login.body["account_id"].get<AccountId>() == account_id);

    // The authenticated state view works with either session token.
    const auto state = request(stack.port, http::verb::get, "/api/state",
                               login.body["token"].get<std::string>());
    REQUIRE(state.status == 200);
    CHECK(state.body["phase"] == "pre_season");
    CHECK(state.body["portfolio"]["cash"].get<Cents>() == kHumanCash);

    // Orders outside a trading window are refused -- the human hasn't
    // started the season, so the market is closed.
    const auto early = request(stack.port, http::verb::post, "/api/order", token,
                               json{{"symbol", "AAA"}, {"side", "buy"}, {"price", 100}, {"qty", 1}});
    CHECK(early.status == 409);
    CHECK(early.body["error"] == "market_closed");

    // Static bundle: the root serves play.html; traversal and misses 404.
    const auto page = request(stack.port, http::verb::get, "/");
    CHECK(page.status == 200);
    CHECK(page.raw == "<html>play</html>");
    CHECK(page.content_type.rfind("text/html", 0) == 0);
    CHECK(request(stack.port, http::verb::get, "/missing.js").status == 404);
    CHECK(request(stack.port, http::verb::get, "/../secret").status == 404);
}

TEST_CASE("a human plays a two-gameweek season entirely over HTTP", "[play][http][capstone]") {
    PlayStack stack(play_config(/*seed=*/42, /*bots=*/4, /*gameweeks=*/2));

    const auto registered = request(stack.port, http::verb::post, "/api/register", "",
                                    json{{"username", "bob"}, {"password", "sesame99"}});
    REQUIRE(registered.status == 200);
    const std::string token = registered.body["token"].get<std::string>();

    // Start the season: gameweek 1's trading window opens.
    const auto started = request(stack.port, http::verb::post, "/api/advance", token);
    REQUIRE(started.status == 200);
    CHECK(started.body["phase"] == "trading_window");
    CHECK(started.body["gameweek"] == 1);

    // Buy against the live market at the last traded price.
    auto state = request(stack.port, http::verb::get, "/api/state", token);
    REQUIRE(state.status == 200);
    const auto price = state.body["prices"]["AAA"].get<std::int64_t>();
    const auto order = request(stack.port, http::verb::post, "/api/order", token,
                               json{{"symbol", "AAA"}, {"side", "buy"}, {"price", price}, {"qty", 2}});
    REQUIRE(order.status == 200);
    REQUIRE(order.body["accepted"].get<bool>());
    const auto filled = order.body["filled"].get<std::int64_t>();
    const auto notional = order.body["notional"].get<Cents>();
    REQUIRE(filled > 0);  // the house IPO ask rests at the opening price

    // The fill reached the same custody ledger every bot settles into.
    state = request(stack.port, http::verb::get, "/api/state", token);
    CHECK(state.body["portfolio"]["cash"].get<Cents>() == kHumanCash - notional);
    bool holds = false;
    for (const auto& row : state.body["portfolio"]["positions"]) {
        if (row["symbol"] == "AAA" && row["qty"].get<std::int64_t>() == filled) holds = true;
    }
    CHECK(holds);

    // Bots trade alongside: give the cadence a moment, then confirm the
    // season STILL hasn't moved -- pacing belongs to the human alone.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    state = request(stack.port, http::verb::get, "/api/state", token);
    CHECK(state.body["phase"] == "trading_window");
    CHECK(state.body["gameweek"] == 1);

    // Play gameweek 1: the resolve returns the result view.
    const auto first = request(stack.port, http::verb::post, "/api/advance", token);
    REQUIRE(first.status == 200);
    CHECK(first.body["phase"] == "trading_window");
    CHECK(first.body["gameweek"] == 2);
    REQUIRE(first.body.contains("resolved"));
    CHECK(first.body["resolved"]["results"].size() == 3);

    // Play gameweek 2: the season completes; further advances are refused.
    const auto second = request(stack.port, http::verb::post, "/api/advance", token);
    REQUIRE(second.status == 200);
    CHECK(second.body["phase"] == "season_complete");
    CHECK(request(stack.port, http::verb::post, "/api/advance", token).status == 409);

    // Final standing: the human ranks in the same leaderboard as the bots,
    // with net worth = ledger cash + holdings at final prices.
    state = request(stack.port, http::verb::get, "/api/state", token);
    REQUIRE(state.status == 200);
    CHECK(state.body["phase"] == "season_complete");
    REQUIRE(state.body["leaderboard"].size() == 5);
    bool ranked = false;
    for (const auto& row : state.body["leaderboard"]) {
        if (row["you"].get<bool>()) {
            ranked = true;
            CHECK(row["name"] == "bob");
            CHECK(row["net_worth"].get<Cents>() ==
                  state.body["portfolio"]["net_worth"].get<Cents>());
        }
    }
    CHECK(ranked);
}
