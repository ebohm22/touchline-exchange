// Phase 13 entry point: the human application. One process serves the web
// app (HTTP + static bundle), runs the live exchange with its bot fleet, and
// paces the season by the human's explicit gameweek commands. Usage:
//
//   season_play [--http-port N] [--web-root path] [--cadence-ms N]
//               [--human-cash CENTS]
//               [--seed N] [--bots N] [--gameweeks N] [--clubs path]
//               [--dividends path] [--days N] [--share-divisor N]
//               [--mm] [--mm-config path] [--margin] [--margin-config path]
//               [--economy] [--economy-config path] [--balanced]
//               [--cash-fraction F] [--cash-sigma S] [--float-multiple F]
//               [--stabilization-window N] [--stabilization-decline F]
//               [--record path] [--observer-port N] [--verbose] [--quiet]
//
// Open http://localhost:<http-port>/ in a browser: register, receive the
// fixed onboarding grant, trade against the live bots, and click "Play
// gameweek" to resolve each week. Ctrl-C exits.
//
// By default the season is the REAL 2024/25 Premier League (real fixtures +
// real scores, from config/season_2024_25.json); bots and the human all start
// on the same fixed grant (--human-cash), and opening prices come from
// config/clubs.json's 2023/24 points. --synthetic runs a seeded Elo season
// instead.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "exchange/auth/auth_service.hpp"
#include "exchange/custody/config_loader.hpp"
#include "exchange/observer/season_recording.hpp"
#include "exchange/server/observer/observer_server.hpp"
#include "exchange/server/web/http_server.hpp"
#include "exchange/sim/archetypes.hpp"
#include "exchange/sim/gameweek_controller.hpp"
#include "exchange/sim/market_maker.hpp"
#include "exchange/sim/play_service.hpp"
#include "exchange/sim/season_simulator.hpp"

namespace {

void usage() {
    std::cerr << "usage: season_play [--http-port N] [--web-root path] [--cadence-ms N]\n"
                 "                   [--human-cash CENTS] [--real-season path] [--synthetic]\n"
                 "                   [--seed N] [--bots N] [--gameweeks N] [--clubs path]\n"
                 "                   [--dividends path] [--days N] [--share-divisor N]\n"
                 "                   [--mm] [--mm-config path] [--margin] [--margin-config path]\n"
                 "                   [--economy] [--economy-config path] [--balanced]\n"
                 "                   [--cash-fraction F] [--cash-sigma S] [--float-multiple F]\n"
                 "                   [--stabilization-window N] [--stabilization-decline F]\n"
                 "                   [--record path] [--observer-port N] [--verbose] [--quiet]\n";
}

std::atomic<bool> g_interrupted{false};
void on_sigint(int) { g_interrupted.store(true); }

}  // namespace

int main(int argc, char** argv) {
    exchange::sim::SeasonConfig config;
    exchange::sim::GameweekControllerConfig play;
    std::string clubs_path = "config/clubs.json";
    std::string dividends_path = "config/dividends.json";
    std::string web_root = "web";
    // The human product replays the REAL 2024/25 Premier League by default
    // (real fixtures + real scores); --synthetic falls back to the seeded Elo
    // world for a purely generated season.
    std::string real_season_path = "config/season_2024_25.json";
    bool use_synthetic = false;
    std::string record_path;
    unsigned short http_port = 8080;
    unsigned short observer_port = 0;
    bool serve_observer = false;
    bool quiet = false;
    bool enable_mm = false;
    std::string mm_config_path;
    // Margin/short-selling is ON by default in the human product so a player
    // can short a club; --no-margin restores the long-only market.
    bool enable_margin = true;
    std::string margin_config_path;
    bool enable_economy = false;
    std::string economy_config_path;
    bool balanced_archetypes = false;
    config.bot_count = 12;
    // Same sim-scale economy default as season_sim (see the note there); when
    // float sizing is on (the default) this is recomputed anyway.
    config.listing.share_divisor = 200;
    // Float is sized to the fleet's deployable capital so the market is
    // tradeable at £2,000 stakes rather than pinned against a giant house ask;
    // --float-multiple overrides, 0 disables.
    config.float_capital_multiple = 1.5;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](const char* flag) {
            if (i + 1 >= argc) {
                std::cerr << flag << " needs a value\n";
                usage();
                std::exit(2);
            }
            return std::string(argv[++i]);
        };
        if (arg == "--http-port") {
            http_port = static_cast<unsigned short>(std::stoul(next("--http-port")));
        } else if (arg == "--web-root") {
            web_root = next("--web-root");
        } else if (arg == "--real-season") {
            real_season_path = next("--real-season");
        } else if (arg == "--synthetic") {
            use_synthetic = true;
        } else if (arg == "--cadence-ms") {
            play.cadence_ms = std::stoi(next("--cadence-ms"));
        } else if (arg == "--human-cash") {
            play.human_starting_cash = std::stoll(next("--human-cash"));
        } else if (arg == "--seed") {
            config.seed = std::stoull(next("--seed"));
        } else if (arg == "--bots") {
            config.bot_count = std::stoul(next("--bots"));
        } else if (arg == "--gameweeks") {
            config.max_gameweeks = static_cast<std::uint32_t>(std::stoul(next("--gameweeks")));
        } else if (arg == "--clubs") {
            clubs_path = next("--clubs");
        } else if (arg == "--dividends") {
            dividends_path = next("--dividends");
        } else if (arg == "--days") {
            config.pre_match_trading_days = std::stoi(next("--days"));
        } else if (arg == "--share-divisor") {
            config.listing.share_divisor = std::stoll(next("--share-divisor"));
        } else if (arg == "--record") {
            record_path = next("--record");
        } else if (arg == "--observer-port") {
            observer_port = static_cast<unsigned short>(std::stoul(next("--observer-port")));
            serve_observer = true;
        } else if (arg == "--mm") {
            enable_mm = true;
        } else if (arg == "--mm-config") {
            mm_config_path = next("--mm-config");
            enable_mm = true;
        } else if (arg == "--margin") {
            enable_margin = true;
        } else if (arg == "--no-margin") {
            enable_margin = false;
        } else if (arg == "--margin-config") {
            margin_config_path = next("--margin-config");
            enable_margin = true;
        } else if (arg == "--economy") {
            enable_economy = true;
        } else if (arg == "--economy-config") {
            economy_config_path = next("--economy-config");
            enable_economy = true;
        } else if (arg == "--balanced") {
            balanced_archetypes = true;
        } else if (arg == "--cash-fraction") {
            config.broker_cash_market_cap_fraction = std::stod(next("--cash-fraction"));
        } else if (arg == "--cash-sigma") {
            config.cash_lognormal_sigma = std::stod(next("--cash-sigma"));
        } else if (arg == "--float-multiple") {
            config.float_capital_multiple = std::stod(next("--float-multiple"));
        } else if (arg == "--stabilization-window") {
            config.stabilization_window_gameweeks =
                static_cast<std::uint32_t>(std::stoul(next("--stabilization-window")));
        } else if (arg == "--stabilization-decline") {
            config.stabilization_price_decline = std::stod(next("--stabilization-decline"));
        } else if (arg == "--verbose") {
            config.verbose = true;
        } else if (arg == "--quiet") {
            quiet = true;
        } else {
            usage();
            return 2;
        }
    }

    try {
        config.clubs = exchange::custody::load_clubs(clubs_path);
        config.dividend_formula = exchange::custody::load_dividend_formula(dividends_path);
        if (!quiet) config.log = &std::cout;

        // Bots start on the same fixed grant as the human, so everyone
        // competes on genuinely equal terms (the human is just another client).
        config.listing.starting_cash = play.human_starting_cash;

        // Replay the real 2024/25 season by default: real fixtures + scores fed
        // through the same SeasonProvider seam the synthetic world uses, so
        // dividends and the final table reflect what actually happened.
        if (!use_synthetic) {
            exchange::custody::SeasonData season =
                exchange::custody::load_season_data(real_season_path);
            config.real_fixtures = std::move(season.fixtures);
            config.real_results = std::move(season.results);
            if (!quiet) {
                std::cout << "season: real 2024/25 replay from " << real_season_path << " ("
                          << config.real_fixtures.size() << " fixtures)\n";
            }
        } else if (!quiet) {
            std::cout << "season: synthetic (seed " << config.seed << ")\n";
        }

        if (enable_mm) {
            config.market_maker = mm_config_path.empty()
                                      ? exchange::sim::MarketMakerConfig{}
                                      : exchange::sim::load_market_maker_config(mm_config_path);
        }
        if (enable_margin) {
            config.margin = margin_config_path.empty()
                                ? exchange::custody::MarginConfig{}
                                : exchange::custody::load_margin_config(margin_config_path);
        }
        if (enable_economy) {
            if (economy_config_path.empty()) {
                config.economy.transaction_fee_bps = 20;
                config.economy.ipo_proceeds_pool_bps = 3000;
                config.economy.pool_funded_dividends = true;
            } else {
                config.economy = exchange::custody::load_economy_config(economy_config_path);
            }
        }
        if (balanced_archetypes) config.archetype_cycle = exchange::sim::balanced_archetype_cycle();

        // The observer stack works for a human-played season exactly as for a
        // headless one -- the recording is appended at the same verified
        // observation points, so the Phase 8 dashboard can spectate this run.
        exchange::observer::SeasonRecording recording;
        if (!record_path.empty() || serve_observer) config.recording = &recording;
        if (!record_path.empty() && !recording.open_jsonl_sink(record_path)) {
            std::cerr << "season_play: cannot open --record file " << record_path << "\n";
            return 1;
        }
        std::unique_ptr<exchange::server::observer::ObserverServer> feed;
        std::thread feed_thread;
        struct FeedGuard {
            std::unique_ptr<exchange::server::observer::ObserverServer>& feed;
            std::thread& thread;
            ~FeedGuard() {
                if (feed) feed->stop();
                if (thread.joinable()) thread.join();
            }
        } feed_guard{feed, feed_thread};
        if (serve_observer) {
            feed = std::make_unique<exchange::server::observer::ObserverServer>(
                exchange::server::observer::ObserverServerConfig{observer_port,
                                                                 /*io_thread_count=*/1,
                                                                 /*batch_size=*/256},
                recording);
            feed_thread = std::thread([&feed] { feed->run(); });
            if (!quiet) {
                std::cout << "observer feed: ws://localhost:" << feed->port() << "\n";
            }
        }

        exchange::sim::SeasonSimulator simulator(std::move(config));
        exchange::sim::GameweekController controller(simulator, play);
        exchange::auth::AuthService auth;
        exchange::sim::PlayService service(controller, auth);
        exchange::server::web::HttpServer http(
            exchange::server::web::HttpServerConfig{http_port, /*io_thread_count=*/2, web_root},
            service);

        controller.start();
        std::thread http_thread([&http] { http.run(); });

        std::cout << "season_play: open http://localhost:" << http.port() << "/ to play\n";
        std::cout << "  (market data feed on ws://localhost:"
                  << simulator.app().server().market_data_port() << ")\n";

        std::signal(SIGINT, on_sigint);
        while (!g_interrupted.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        std::cout << "\nseason_play: shutting down\n";
        http.stop();
        http_thread.join();
        controller.stop();
        if (!record_path.empty()) recording.close_jsonl_sink();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "season_play: " << error.what() << "\n";
        return 1;
    }
}
