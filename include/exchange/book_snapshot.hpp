#pragma once

#include <cstdint>
#include <vector>

#include "types.hpp"

namespace exchange {

// One aggregated price level of the book. Individual orders, ids, and arrival
// order are deliberately NOT exposed — the snapshot is for UI / market data, which
// only need depth aggregates.
struct PriceLevel {
    Price         price;
    Qty           aggregate_qty;  // sum of remaining qty across all orders at this price
    std::uint32_t order_count;    // number of resting orders at this price

    friend bool operator==(const PriceLevel&, const PriceLevel&) = default;
};

// Top-of-book view. bids are highest-price-first, asks are lowest-price-first.
// Empty price levels never appear.
struct BookSnapshot {
    std::vector<PriceLevel> bids;
    std::vector<PriceLevel> asks;
};

}  // namespace exchange
