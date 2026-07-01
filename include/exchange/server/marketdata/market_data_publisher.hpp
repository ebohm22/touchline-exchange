#pragma once

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "exchange/server/marketdata/market_event.hpp"
#include "exchange/server/outbound_sink.hpp"

namespace exchange::server::marketdata {

// Per-symbol pub/sub registry. publish() is called synchronously from a
// SymbolEngineActor's worker thread and must stay fast: it copies the
// current subscriber list under lock, then calls every delivery callback
// AFTER releasing the lock -- both to keep the critical section tiny and so
// a callback that re-enters the publisher (e.g. to unsubscribe itself)
// cannot deadlock against its own publish() call.
class MarketDataPublisher {
public:
    void subscribe(const std::string& symbol, SessionId session, MarketDataDeliverFn deliver) {
        std::lock_guard<std::mutex> lock(mutex_);
        subscribers_by_symbol_[symbol][session] = std::move(deliver);
    }

    void unsubscribe(const std::string& symbol, SessionId session) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = subscribers_by_symbol_.find(symbol);
        if (it == subscribers_by_symbol_.end()) return;
        it->second.erase(session);
    }

    void unsubscribe_all(SessionId session) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [symbol, subscribers] : subscribers_by_symbol_) {
            subscribers.erase(session);
        }
    }

    void publish(const std::string& symbol, const MarketDataEvent& event) {
        std::vector<MarketDataDeliverFn> deliverers;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = subscribers_by_symbol_.find(symbol);
            if (it == subscribers_by_symbol_.end()) return;
            deliverers.reserve(it->second.size());
            for (auto& [session, deliver] : it->second) {
                deliverers.push_back(deliver);
            }
        }
        for (auto& deliver : deliverers) {
            deliver(event);
        }
    }

private:
    std::mutex mutex_;
    std::unordered_map<std::string, std::unordered_map<SessionId, MarketDataDeliverFn>> subscribers_by_symbol_;
};

}  // namespace exchange::server::marketdata
