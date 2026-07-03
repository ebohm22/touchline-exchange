#pragma once

#include <cstddef>
#include <memory>
#include <optional>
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
#include "exchange/custody/margin_engine.hpp"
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
    // Closed economy. Default (all-zero, pool_funded off)
    // reproduces the prior behavior exactly: no transaction fee, no IPO
    // diversion, dividends unfunded new money, the pool untouched.
    custody::EconomyConfig economy;
    // Optional per-signup starting-cash schedule, consumed in signup order by the registry. Empty (default) ==
    // every broker gets listing.starting_cash uniformly.
    std::vector<custody::Cents> broker_cash_schedule;
    // nullopt (default) means no MarginEngine, shorting disabled at the
    // gateway. When set, a MarginEngine
    // is constructed over this Application's own ledger + live price cache and
    // wired into the gateway, the dividend engine's post-payout re-check, and
    // exposed via margin_engine() for the season harness's LiquidationExecutor.
    std::optional<custody::MarginConfig> margin;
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

    // Underwriter stabilization-window control, delegated to the house client:
    // reprice the resting IPO ask down its declining schedule, or retire it to
    // inert treasury at the window close (returning the treasury quantity).
    void reprice_house(const custody::Symbol& symbol, exchange::Price new_price) {
        house_.reprice(symbol, new_price);
    }
    custody::Shares retire_house(const custody::Symbol& symbol) { return house_.retire(symbol); }

    ExchangeServer& server() { return server_; }
    custody::CustodyLedger& ledger() { return ledger_; }
    const custody::CustodyLedger& ledger() const { return ledger_; }
    custody::AccountRegistry& registry() { return registry_; }
    custody::DividendEngine& dividends() { return dividends_; }
    SeasonController& season_controller() { return season_; }
    Scheduler& scheduler() { return scheduler_; }
    LastTradeCache& price_cache() { return cache_; }
    const LastTradeCache& price_cache() const { return cache_; }
    // Null iff config.margin was nullopt (margin system not wired).
    custody::MarginEngine* margin_engine() { return margin_engine_ ? &*margin_engine_ : nullptr; }
    // The LIQUIDATOR_ACCOUNT session credential this Application
    // generated at construction; empty iff margin is not wired. The season
    // harness's LiquidationExecutor authenticates with this over the same
    // gateway as any client -- never exposed to browsers/bots.
    const std::string& liquidator_token() const { return liquidator_token_; }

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
    // Constructed in the constructor BODY (conditionally, when config.margin
    // is set) rather than the init list: MarginEngine needs cache_ (the
    // PriceOracle) to already exist, and dividends_ needs the resulting
    // pointer wired via DividendEngine::set_margin_engine for the same
    // ordering reason. Declaration position doesn't matter for either, since
    // both wirings happen after every member is already constructed.
    std::optional<custody::MarginEngine> margin_engine_;
    std::string liquidator_token_;  // empty iff config.margin is nullopt
    Scheduler scheduler_;
};

}  // namespace exchange::server::app
