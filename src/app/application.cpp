#include "exchange/app/application.hpp"

#include <random>
#include <utility>

#include "exchange/custody/listing_book.hpp"
#include "exchange/custody/sqlite_store.hpp"
#include "exchange/server/symbol_registry.hpp"

namespace exchange::server::app {

namespace {

// A random 128-bit token rendered as 32 lowercase hex chars -- same shape and
// security bar as AccountRegistry's signup token (play money, not real auth).
std::string generate_liquidator_token() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<std::uint64_t> dist;
    const std::uint64_t hi = dist(rng);
    const std::uint64_t lo = dist(rng);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (std::uint64_t half : {hi, lo}) {
        for (int shift = 60; shift >= 0; shift -= 4) out.push_back(kHex[(half >> shift) & 0xF]);
    }
    return out;
}

}  // namespace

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
      ledger_(*store_, config_.economy),
      registry_(*store_, ledger_, config_.listing.starting_cash, config_.broker_cash_schedule),
      season_(ledger_, registry_),
      ctx_{&registry_, &ledger_, /*prices*/ nullptr, season_.freeze_flag()},
      server_(with_club_symbols(config_), &ctx_),
      cache_(server_.market_data_publisher()),
      house_(server_.router(), server_.outbound_sink(), ledger_, server_.reserve_session()),
      dividends_(ledger_, *store_, config_.dividend_formula, /*margin_engine*/ nullptr,
                 config_.economy.pool_funded_dividends),
      scheduler_(season, dividends_, std::move(clock)) {
    // net_worth values holdings at the live cache (filled in now that it exists).
    ctx_.prices = &cache_;

    // Construct the margin engine over this Application's own ledger + live
    // price cache (both already exist above this point), then wire it into
    // the gateway's per-order check and the dividend engine's post-payout
    // re-check. nullopt (the default) leaves the gateway with shorting
    // refused outright.
    if (config_.margin) {
        margin_engine_.emplace(ledger_, cache_, *config_.margin);
        ctx_.margin_config = &*config_.margin;
        ctx_.margin_engine = &*margin_engine_;
        dividends_.set_margin_engine(&*margin_engine_);
        liquidator_token_ = generate_liquidator_token();
        ctx_.liquidator_token = &liquidator_token_;
    }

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
