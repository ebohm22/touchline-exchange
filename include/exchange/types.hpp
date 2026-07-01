#pragma once

#include <cstdint>

// Core scalar types for the matching engine.
//
// Price and quantity are INTEGERS, never floating point — a `double` cannot
// represent 0.1 exactly, and price comparisons/accumulations would eventually be
// wrong. Human-readable conversion happens only at a UI boundary, which does not
// exist in Phase 1.

namespace exchange {

using Price   = std::int64_t;   // integer ticks; signed so `price <= 0` is validatable
using Qty     = std::int64_t;   // discrete units; signed so a negative qty is rejectable
using OrderId = std::uint64_t;  // monotonic, engine-assigned; 0 == NO_ORDER_ID

enum class Side : std::uint8_t { Buy, Sell };

enum class OrderType : std::uint8_t { Limit, Market };

// Reserved OrderId meaning "no id assigned" (e.g. a rejected submit). Real ids
// start at 1 and only advance for accepted orders.
inline constexpr OrderId NO_ORDER_ID = 0;

// Documented sane input bounds. These are PLACEHOLDERS, not venue-real limits —
// adversarial input beyond them is rejected rather than risking overflow downstream.
inline constexpr Qty   MAX_QTY   = 1'000'000'000;      // 1e9 units per order
inline constexpr Price MAX_PRICE = 1'000'000'000'000;  // 1e12 ticks

}  // namespace exchange
