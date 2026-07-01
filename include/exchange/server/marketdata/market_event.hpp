#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <variant>
#include <vector>

#include "exchange/book_snapshot.hpp"
#include "exchange/types.hpp"

namespace exchange::server::marketdata {

// Sent once, immediately after a subscribe request, before any incremental
// event for that symbol. sequence is the sequence of the most recently
// published event as of the moment this snapshot was taken (0 if none yet)
// -- the first incremental event the subscriber sees afterward is always
// sequence + 1.
struct SnapshotEvent {
    std::string symbol;
    std::uint64_t sequence;
    std::vector<exchange::PriceLevel> bids;
    std::vector<exchange::PriceLevel> asks;
};

// One per executed fill, not aggregated across fills in the same submit.
struct TradeEvent {
    std::string symbol;
    std::uint64_t sequence;
    exchange::Price price;
    exchange::Qty qty;
};

// A price level's aggregate quantity changed. qty == 0 means the level was
// removed entirely (no resting quantity left at that price).
struct BookUpdateEvent {
    std::string symbol;
    std::uint64_t sequence;
    exchange::Side side;
    exchange::Price price;
    exchange::Qty qty;
};

using MarketDataEvent = std::variant<SnapshotEvent, TradeEvent, BookUpdateEvent>;

using MarketDataDeliverFn = std::function<void(MarketDataEvent)>;

}  // namespace exchange::server::marketdata
