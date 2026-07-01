// Process entry point for the Fantasy EPL Exchange (Phase 6). It composes the
// full brokerage application -- exchange + custody ledger + house/IPO + dividend
// scheduler -- and runs it. Usage:
//   exchange_server_main [clubs.json] [season.json] [dividends.json] [db_path]
// Defaults: config/clubs.json, config/season_2025.json, config/dividends.json,
// and exchange.db (SQLite; pass "" for an ephemeral in-memory run). Order-entry
// TCP is 9000, market data (WebSocket) 9001, browser order entry (WebSocket) 9002.

#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>

#include "exchange/app/application.hpp"
#include "exchange/custody/config_loader.hpp"

namespace {

exchange::server::app::Application* g_app = nullptr;

void handle_signal(int) {
    if (g_app) g_app->stop();
}

std::int64_t wall_clock_epoch_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

int main(int argc, char** argv) {
    const std::string clubs_path = argc > 1 ? argv[1] : "config/clubs.json";
    const std::string season_path = argc > 2 ? argv[2] : "config/season_2025.json";
    const std::string dividends_path = argc > 3 ? argv[3] : "config/dividends.json";
    const std::string db_path = argc > 4 ? argv[4] : "exchange.db";

    exchange::server::app::ApplicationConfig config;
    config.server.port = 9000;
    config.server.market_data_port = 9001;
    config.server.order_entry_ws_port = 9002;
    config.server.io_thread_count = std::max<std::size_t>(1, std::thread::hardware_concurrency());
    config.db_path = db_path;
    config.clubs = exchange::custody::load_clubs(clubs_path);
    config.dividend_formula = exchange::custody::load_dividend_formula(dividends_path);

    // The season provider must outlive the application (borrowed by the scheduler).
    exchange::custody::StaticSeasonProvider season = exchange::custody::load_static_season(season_path);

    exchange::server::app::Application app(std::move(config), season, wall_clock_epoch_s);
    g_app = &app;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    // The gameweek scheduler runs on its own thread, checking fixture times a few
    // times a minute (hour/day-granularity triggers need no finer resolution).
    std::thread scheduler_thread([&app] { app.scheduler().run(/*poll_interval_ms=*/30'000); });

    std::cout << "exchange_server_main: Fantasy EPL Exchange listening on 9000 (order entry, TCP), "
                 "9001 (market data, WebSocket), 9002 (order entry, WebSocket); "
              << app.registry().all_accounts().size() << " accounts loaded, " << "db='" << db_path << "'\n";

    app.server().run();  // blocks until stop()

    app.scheduler().stop();
    if (scheduler_thread.joinable()) scheduler_thread.join();
    std::cout << "exchange_server_main: shut down cleanly\n";
    return 0;
}
