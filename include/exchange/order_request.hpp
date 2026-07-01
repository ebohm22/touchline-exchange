#pragma once

#include <cstdint>
#include <vector>

#include "fill.hpp"
#include "types.hpp"

namespace exchange {

// What a caller submits. Carries NO id / original_qty / timestamp — the engine
// assigns those. This is the trust boundary: a (future) network client cannot
// forge an id, and this is the exact DTO a network handler would deserialize into.
struct OrderRequest {
    Side      side;
    OrderType type;
    Price     price;  // integer ticks; IGNORED (and not validated) for Market orders
    Qty       qty;
};

// Outcome status of a submit.
//   Rejected        — invalid input; book unchanged, no id assigned.
//   Accepted        — zero filled: rested as a limit, or a market into an empty book.
//   Filled          — fully filled; nothing rests.
//   PartiallyFilled — 0 < filled < original (limit remainder rests; market remainder
//                     is discarded).
enum class OrderStatus : std::uint8_t { Accepted, PartiallyFilled, Filled, Rejected };

// Why a submit was rejected. None unless status == Rejected.
enum class RejectReason : std::uint8_t { None, BadQty, BadPrice, BadSide, UnknownType };

// The result of submit_order. A bare vector<Fill> could not carry the
// engine-assigned id, an accept/reject signal, or a reason, so this richer type is
// the contract.
struct SubmitResult {
    OrderStatus       status;
    OrderId           id;             // engine-assigned; NO_ORDER_ID when Rejected
    std::vector<Fill> fills;          // best-price-first, then FIFO within a level
    RejectReason      reject_reason;  // None unless Rejected
    Qty               resting_qty;    // remainder left resting in the book (0 if none)
};

}  // namespace exchange
