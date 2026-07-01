#include "exchange/app/application.hpp"

#include <utility>

#include "exchange/custody/listing_book.hpp"
#include "exchange/custody/sqlite_store.hpp"
#include "exchange/server/symbol_registry.hpp"

namespace exchange::server::app {

std::unique_ptr<custody::PersistentStore> Application::make_store(const std::string& db_path) {
    if (db_path.empty()) return std::make_unique<custody::NullStore>();
    return std::make_unique<custody::SqliteStore>(db_path);
}

ExchangeServerConfig Application::with_club_symbols(const ApplicationConfig& config) {
    ExchangeServerConfig server = config.server;
    SymbolRegistry registry;
    registry.symbols.reserve(config.clubs.size());
    for (const auto& club : config.clubs) registry.symbols.push_back(club.symbol);
    server.symbols_override = std::move(registry);
    return server;
}

Application::Application(ApplicationConfig config, const custody::SeasonProvider& season,
                        Scheduler::Clock clock)
    : config_(std::move(config)),
      store_(make_store(config_.db_path)),
      ledger_(*store_),
      registry_(*store_, ledger_, config_.listing.starting_cash),
      season_(ledger_, registry_),
      ctx_{&registry_, &ledger_, /*prices*/ nullptr, season_.freeze_flag()},
      server_(with_club_symbols(config_), &ctx_),
      cache_(server_.market_data_publisher()),
      house_(server_.router(), server_.outbound_sink(), ledger_, server_.reserve_session()),
      dividends_(ledger_, *store_, config_.dividend_formula),
      scheduler_(season, dividends_, std::move(clock)) {
    // net_worth values holdings at the live cache (filled in now that it exists).
    ctx_.prices = &cache_;

    // Run the listing/IPO for each club: seed the opening price into the cache,
    // then have the house issue + rest the inventory. Idempotent across restart.
    for (const auto& club : config_.clubs) {
        const custody::Shares shares = custody::total_shares(club, config_.listing);
        const exchange::Price open = custody::opening_price(club, config_.listing);
        cache_.track(club.symbol, open);
        house_.list(club.symbol, shares, open);
    }
}

Application::~Application() { stop(); }

void Application::stop() {
    // Drain the server (and its actor threads) before the brokerage members are
    // torn down, so no late fill can reach the house/cache during destruction.
    server_.stop();
}

}  // namespace exchange::server::app
