#pragma once

#include <cstdint>

#include "types.hpp"

namespace exchange {

// An immutable record of a single (resting, incoming) match event.
//
// One Fill is emitted per matched pair — same-price resting orders are NEVER
// aggregated into one Fill. Fills are value types: copyable, comparable, and
// trivially serializable, so the audit/replay stream can be piped to a file or
// another thread later without touching the match loop.
struct Fill {
    OrderId       resting_order_id;   // the maker (was resting in the book)
    OrderId       incoming_order_id;  // the taker / aggressor
    Side          aggressor_side;     // side of the incoming order
    Price         trade_price;        // == the resting (maker) price, always
    Qty           trade_qty;          // matched quantity
    std::uint64_t sequence;           // engine-global monotonic fill sequence

    friend bool operator==(const Fill&, const Fill&) = default;
};

}  // namespace exchange
