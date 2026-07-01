#pragma once

#include <mutex>
#include <unordered_map>
#include <variant>

#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/server/marketdata/market_data_publisher.hpp"
#include "exchange/server/marketdata/market_event.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

namespace exchange::server::app {

// An in-process consumer of the PUBLIC Phase 3 market-data feed that keeps the
// latest traded price per symbol. This is exactly the "price discovery is
// public" use the design permits: net worth reads current prices
// here, never any private/per-account data. Seeded with each club's opening
// price at listing so net worth is well-defined before the first trade.
//
// It implements custody::PriceOracle so the ledger and gateway depend only on
// that interface, not on the market-data stack. Its delivery callback fires on a
// SymbolEngineActor worker thread (via the publisher), so the price map is
// mutex-guarded; last_price() is read on the order/query path.
class LastTradeCache : public custody::PriceOracle {
public:
    // A reserved market-data SessionId distinct from any real subscriber's.
    static constexpr SessionId kSession = static_cast<SessionId>(-1);

    explicit LastTradeCache(marketdata::MarketDataPublisher& publisher, SessionId session = kSession)
        : publisher_(publisher), session_(session) {}

    ~LastTradeCache() override { publisher_.unsubscribe_all(session_); }

    LastTradeCache(const LastTradeCache&) = delete;
    LastTradeCache& operator=(const LastTradeCache&) = delete;

    // Seed the opening price and subscribe to the symbol's live trade feed.
    void track(const custody::Symbol& symbol, exchange::Price opening_price) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            price_by_symbol_[symbol] = opening_price;
        }
        publisher_.subscribe(symbol, session_,
                             [this](marketdata::MarketDataEvent event) { on_event(event); });
    }

    exchange::Price last_price(const custody::Symbol& symbol) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = price_by_symbol_.find(symbol);
        return it == price_by_symbol_.end() ? 0 : it->second;
    }

private:
    void on_event(const marketdata::MarketDataEvent& event) {
        if (const auto* trade = std::get_if<marketdata::TradeEvent>(&event)) {
            std::lock_guard<std::mutex> lock(mutex_);
            price_by_symbol_[trade->symbol] = trade->price;
        }
    }

    marketdata::MarketDataPublisher& publisher_;
    SessionId session_;
    mutable std::mutex mutex_;
    std::unordered_map<custody::Symbol, exchange::Price> price_by_symbol_;
};

}  // namespace exchange::server::app
