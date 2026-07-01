#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "exchange/app/house_client.hpp"
#include "exchange/app/last_trade_cache.hpp"
#include "exchange/app/scheduler.hpp"
#include "exchange/app/season_controller.hpp"
#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/dividend_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/server/exchange_server.hpp"
#include "exchange/server/orderentry/brokerage_context.hpp"

namespace exchange::server::app {

struct ApplicationConfig {
    ExchangeServerConfig server;  // ports / io threads; symbols are filled from clubs
    std::string db_path;          // "" -> in-memory (NullStore); else a SQLite file
    std::vector<custody::ClubConfig> clubs;
    custody::ListingParams listing;
    custody::DividendFormula dividend_formula;
};

// The Phase 6 application: composes the whole brokerage stack -- durable store,
// custody ledger, account registry, house/IPO, last-trade cache, dividend engine,
// season controller, and gameweek scheduler -- on top of an ExchangeServer, wired
// through a BrokerageContext. Listing the clubs is idempotent, so reconstructing
// an Application with the same db_path restores all state (accounts, cash,
// positions, paid gameweeks) and re-lists only the house's remaining inventory.
//
// The SeasonProvider is borrowed and must outlive the Application.
class Application {
public:
    Application(ApplicationConfig config, const custody::SeasonProvider& season, Scheduler::Clock clock);
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    // Stop trading + drain the server (idempotent; safe before destruction).
    void stop();

    ExchangeServer& server() { return server_; }
    custody::CustodyLedger& ledger() { return ledger_; }
    custody::AccountRegistry& registry() { return registry_; }
    custody::DividendEngine& dividends() { return dividends_; }
    SeasonController& season_controller() { return season_; }
    Scheduler& scheduler() { return scheduler_; }
    LastTradeCache& price_cache() { return cache_; }

private:
    static std::unique_ptr<custody::PersistentStore> make_store(const std::string& db_path);
    static ExchangeServerConfig with_club_symbols(const ApplicationConfig& config);

    ApplicationConfig config_;
    std::unique_ptr<custody::PersistentStore> store_;
    custody::CustodyLedger ledger_;
    custody::AccountRegistry registry_;
    SeasonController season_;
    orderentry::BrokerageContext ctx_;
    ExchangeServer server_;
    LastTradeCache cache_;
    HouseClient house_;
    custody::DividendEngine dividends_;
    Scheduler scheduler_;
};

}  // namespace exchange::server::app
