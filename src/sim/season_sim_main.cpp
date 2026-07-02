// Phase 7 entry point: simulate a full synthetic season against the real
// exchange + brokerage stack, from one command (success criterion 1). Usage:
//
//   season_sim [--seed N] [--bots N] [--gameweeks N] [--archetype NAME]
//              [--clubs path] [--dividends path] [--days N] [--csv path]
//              [--verbose] [--quiet]
//
// Defaults: seed 42, 20 bots, the full 38-gameweek season over the committed
// config/clubs.json + config/dividends.json, progress on stdout. The report
// (canonical form) always prints; rerunning with the same seed reproduces it
// byte for byte. --csv writes per-gameweek closing prices for plotting.

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>

#include "exchange/custody/config_loader.hpp"
#include "exchange/sim/season_simulator.hpp"

namespace {

void usage() {
    std::cerr << "usage: season_sim [--seed N] [--bots N] [--gameweeks N] [--archetype NAME]\n"
                 "                  [--clubs path] [--dividends path] [--days N] [--share-divisor N]\n"
                 "                  [--csv path] [--verbose] [--quiet]\n";
}

}  // namespace

int main(int argc, char** argv) {
    exchange::sim::SeasonConfig config;
    std::string clubs_path = "config/clubs.json";
    std::string dividends_path = "config/dividends.json";
    std::string csv_path;
    bool quiet = false;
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

        exchange::sim::SeasonSimulator simulator(std::move(config));
        const exchange::sim::SeasonReport report = simulator.run();

        std::cout << "\n" << report.canonical();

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
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "season_sim: " << error.what() << "\n";
        return 1;
    }
}
