// Phase 7 entry point: simulate a full synthetic season against the real
// exchange + brokerage stack, from one command (success criterion 1). Usage:
//
//   season_sim [--seed N] [--bots N] [--gameweeks N] [--archetype NAME]
//              [--clubs path] [--dividends path] [--days N] [--csv path]
//              [--record path] [--observer-port N] [--pace-ms N]
//              [--verbose] [--quiet]
//
// Defaults: seed 42, 20 bots, the full 38-gameweek season over the committed
// config/clubs.json + config/dividends.json, progress on stdout. The report
// (canonical form) always prints; rerunning with the same seed reproduces it
// byte for byte. --csv writes per-gameweek closing prices for plotting.
//
// Observer flags: --record writes the season recording as JSON-lines
// (one SeasonEvent per line -- load it in the dashboard later, no live
// process needed); --observer-port serves the live observer WebSocket feed on
// that port, during the run and afterwards until Ctrl-C, so a dashboard can
// watch the season happen and then scrub it; --pace-ms slows the harness down
// to a humanly watchable speed (presentation only -- 0, the default, changes
// nothing).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "exchange/custody/config_loader.hpp"
#include "exchange/observer/projections.hpp"
#include "exchange/observer/season_metrics.hpp"
#include "exchange/observer/season_recording.hpp"
#include "exchange/server/observer/observer_server.hpp"
#include "exchange/sim/archetypes.hpp"
#include "exchange/sim/market_maker.hpp"
#include "exchange/sim/season_simulator.hpp"

namespace {

void usage() {
    std::cerr << "usage: season_sim [--seed N] [--bots N] [--gameweeks N] [--archetype NAME]\n"
                 "                  [--clubs path] [--dividends path] [--days N] [--share-divisor N]\n"
                 "                  [--csv path] [--record path] [--observer-port N] [--pace-ms N]\n"
                 "                  [--mm] [--mm-config path] [--mm-naive]\n"
                 "                  [--margin] [--margin-config path]\n"
                 "                  [--economy] [--economy-config path] [--balanced]\n"
                 "                  [--cash-fraction F] [--cash-sigma S] [--float-multiple F] [--metrics]\n"
                 "                  [--verbose] [--quiet]\n";
}

// Ctrl-C handling for the post-season serving phase only. A plain flag +
// polling wait is the async-signal-safe idiom; this is CLI shutdown UX, not
// harness synchronization (the season itself is long since finished).
std::atomic<bool> g_interrupted{false};
void on_sigint(int) { g_interrupted.store(true); }

}  // namespace

int main(int argc, char** argv) {
    exchange::sim::SeasonConfig config;
    std::string clubs_path = "config/clubs.json";
    std::string dividends_path = "config/dividends.json";
    std::string csv_path;
    std::string record_path;
    unsigned short observer_port = 0;
    bool serve_observer = false;
    bool quiet = false;
    // Market maker: --mm turns it on with built-in defaults;
    // --mm-config loads tuned parameters from committed JSON; --mm-naive runs
    // the deliberate always-tight baseline (windows off) for the
    // adverse-selection A/B comparison.
    bool enable_mm = false;
    bool mm_naive = false;
    std::string mm_config_path;
    // --margin turns on the margin system with built-in defaults;
    // --margin-config loads tuned parameters (initial_buffer, maintenance_
    // ratio, short_interest_cap_fraction, grace_window_s, liquidation_*) from
    // committed JSON, same pattern as --mm-config.
    bool enable_margin = false;
    std::string margin_config_path;
    // --economy turns on the closed economy (transaction fee + IPO
    // diversion funding a pool-funded dividend) with built-in defaults;
    // --economy-config loads tuned bps from JSON. --balanced swaps in the
    // rebalanced archetype population; --cash-fraction / --cash-sigma set the
    // starting-cash distribution; --metrics prints the Section 1 diagnostics.
    bool enable_economy = false;
    std::string economy_config_path;
    bool balanced_archetypes = false;
    double cash_fraction = 0.0;
    double cash_sigma = 0.0;
    // --float-multiple sizes total opening market cap to this multiple of the
    // fleet's aggregate deployable capital (share_divisor recomputed).
    double float_multiple = 0.0;
    // Underwriter stabilization window: --stabilization-window N runs the
    // house's declining IPO ask for N gameweeks then retires the remainder to
    // treasury; --stabilization-decline F is the per-gameweek price step-down.
    unsigned stabilization_window = 0;
    double stabilization_decline = 0.0;
    bool show_metrics = false;
    config.bot_count = 20;
    // The sim's default economy: a higher divisor than production's 50 keeps
    // the house's IPO overhang small relative to a 20-bot fleet's wealth, so
    // the season trades on secondary-market price discovery instead of
    // grinding all year against a giant fixed-price house ask. Production
    // sizing assumes far more brokers than a simulation runs; --share-divisor
    // restores it if wanted.
    config.listing.share_divisor = 200;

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
        if (arg == "--seed") {
            config.seed = std::stoull(next("--seed"));
        } else if (arg == "--bots") {
            config.bot_count = std::stoul(next("--bots"));
        } else if (arg == "--gameweeks") {
            config.max_gameweeks = static_cast<std::uint32_t>(std::stoul(next("--gameweeks")));
        } else if (arg == "--archetype") {
            config.only_archetype = next("--archetype");
        } else if (arg == "--clubs") {
            clubs_path = next("--clubs");
        } else if (arg == "--dividends") {
            dividends_path = next("--dividends");
        } else if (arg == "--days") {
            config.pre_match_trading_days = std::stoi(next("--days"));
        } else if (arg == "--share-divisor") {
            config.listing.share_divisor = std::stoll(next("--share-divisor"));
        } else if (arg == "--csv") {
            csv_path = next("--csv");
        } else if (arg == "--record") {
            record_path = next("--record");
        } else if (arg == "--observer-port") {
            observer_port = static_cast<unsigned short>(std::stoul(next("--observer-port")));
            serve_observer = true;  // 0 still serves, on an OS-assigned port
        } else if (arg == "--pace-ms") {
            config.pace_ms = std::stoi(next("--pace-ms"));
        } else if (arg == "--mm") {
            enable_mm = true;
        } else if (arg == "--mm-config") {
            mm_config_path = next("--mm-config");
            enable_mm = true;
        } else if (arg == "--mm-naive") {
            mm_naive = true;
            enable_mm = true;
        } else if (arg == "--margin") {
            enable_margin = true;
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
            cash_fraction = std::stod(next("--cash-fraction"));
        } else if (arg == "--cash-sigma") {
            cash_sigma = std::stod(next("--cash-sigma"));
        } else if (arg == "--float-multiple") {
            float_multiple = std::stod(next("--float-multiple"));
        } else if (arg == "--stabilization-window") {
            stabilization_window = static_cast<unsigned>(std::stoul(next("--stabilization-window")));
        } else if (arg == "--stabilization-decline") {
            stabilization_decline = std::stod(next("--stabilization-decline"));
        } else if (arg == "--metrics") {
            show_metrics = true;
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

        if (enable_mm) {
            exchange::sim::MarketMakerConfig mm = mm_config_path.empty()
                                                      ? exchange::sim::MarketMakerConfig{}
                                                      : exchange::sim::load_market_maker_config(mm_config_path);
            config.market_maker = mm_naive ? mm.naive_windows() : mm;
            if (!quiet) {
                std::cout << "market maker: enabled" << (mm_naive ? " (naive always-tight baseline)" : "")
                          << (mm_config_path.empty() ? " with default config" : " from " + mm_config_path)
                          << "\n";
            }
        }

        if (enable_margin) {
            config.margin = margin_config_path.empty()
                                ? exchange::custody::MarginConfig{}
                                : exchange::custody::load_margin_config(margin_config_path);
            if (!quiet) {
                std::cout << "margin/short-selling: enabled"
                          << (margin_config_path.empty() ? " with default config" : " from " + margin_config_path)
                          << "\n";
            }
        }

        // Closed economy. Built-in defaults match
        // config/economy.json: 0.20% per-side fee, 30% IPO diversion, pool-funded.
        if (enable_economy) {
            if (economy_config_path.empty()) {
                config.economy.transaction_fee_bps = 20;
                config.economy.ipo_proceeds_pool_bps = 3000;
                config.economy.pool_funded_dividends = true;
            } else {
                config.economy = exchange::custody::load_economy_config(economy_config_path);
            }
            if (!quiet) {
                std::cout << "closed economy: enabled"
                          << (economy_config_path.empty() ? " with default config"
                                                          : " from " + economy_config_path)
                          << " (fee " << config.economy.transaction_fee_bps << "bps, ipo "
                          << config.economy.ipo_proceeds_pool_bps << "bps)\n";
            }
        }
        if (balanced_archetypes) config.archetype_cycle = exchange::sim::balanced_archetype_cycle();
        config.broker_cash_market_cap_fraction = cash_fraction;
        config.cash_lognormal_sigma = cash_sigma;
        config.float_capital_multiple = float_multiple;
        config.stabilization_window_gameweeks = stabilization_window;
        config.stabilization_price_decline = stabilization_decline;

        // The observer stack: one recording, appended by the
        // harness, optionally written through to disk and/or served live.
        exchange::observer::SeasonRecording recording;
        if (!record_path.empty() || serve_observer || show_metrics) config.recording = &recording;
        if (!record_path.empty() && !recording.open_jsonl_sink(record_path)) {
            std::cerr << "season_sim: cannot open --record file " << record_path << "\n";
            return 1;
        }
        std::unique_ptr<exchange::server::observer::ObserverServer> feed;
        std::thread feed_thread;
        // Stops + joins the feed on EVERY exit path (stop() is idempotent);
        // without this, an exception during the season would unwind past a
        // joinable std::thread and terminate.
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
                std::cout << "observer feed: ws://localhost:" << feed->port()
                          << " (open web/observer.html and connect)\n";
            }
        }

        exchange::sim::SeasonSimulator simulator(std::move(config));
        const exchange::sim::SeasonReport report = simulator.run();

        std::cout << "\n" << report.canonical();

        // Market-balance diagnostics: computed from the same recording
        // the dashboard renders, so the CLI number is the dashboard number.
        if (show_metrics && config.recording != nullptr) {
            const auto metrics = exchange::observer::compute_market_balance(
                recording, config.dividend_formula, recording.latest_sequence());
            std::cout << "\n" << metrics.summary();
            const auto pool = exchange::observer::pool_history(recording, recording.latest_sequence());
            if (!pool.empty()) {
                exchange::custody::Cents lo = pool.front().balance, hi = pool.front().balance;
                for (const auto& p : pool) {
                    lo = std::min(lo, p.balance);
                    hi = std::max(hi, p.balance);
                }
                std::cout << "  dividend pool range over season: [" << lo << ", " << hi << "], final "
                          << pool.back().balance << "\n";
            }
            if (report.market_maker) {
                const auto& mm = *report.market_maker;
                std::cout << "  MM fee-adjusted spread capture: " << mm.realized_spread << " (fees "
                          << mm.fees_paid << " already netted); directional exposure: "
                          << mm.directional_exposure << "\n";
            }
            if (!report.treasury.empty()) {
                exchange::custody::Shares total = 0;
                for (const auto& [symbol, shares] : report.treasury) total += shares;
                std::cout << "  treasury: " << report.treasury.size() << " clubs, " << total
                          << " shares retired\n";
            }
        }

        if (!csv_path.empty()) {
            std::ofstream csv(csv_path);
            csv << "gameweek";
            if (!report.per_gameweek.empty()) {
                for (const auto& [symbol, price] : report.per_gameweek.front().closing_price) {
                    csv << "," << symbol;
                }
            }
            csv << "\n";
            for (const auto& gw : report.per_gameweek) {
                csv << gw.gameweek;
                for (const auto& [symbol, price] : gw.closing_price) csv << "," << price;
                csv << "\n";
            }
            std::cout << "price series written to " << csv_path << "\n";
        }

        if (!record_path.empty()) {
            recording.close_jsonl_sink();
            std::cout << "season recording (" << recording.size() << " events) written to "
                      << record_path << "\n";
        }
        if (feed) {
            std::cout << "season complete -- observer feed still serving on ws://localhost:"
                      << feed->port() << "; Ctrl-C to exit\n";
            std::signal(SIGINT, on_sigint);
            while (!g_interrupted.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            feed->stop();
            feed_thread.join();
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "season_sim: " << error.what() << "\n";
        return 1;
    }
}
