#pragma once

#include <cstddef>
#include <functional>
#include <limits>
#include <memory>

#include "book_snapshot.hpp"
#include "fill.hpp"
#include "order_request.hpp"
#include "types.hpp"

namespace exchange {

// A single-symbol, single-threaded, in-memory price-time-priority matching engine.
//
// This narrow interface is the ONLY way to touch the book. The book itself is
// fully private (PImpl) so nothing — not even tests — can reach in. The engine
// knows nothing about symbols, threads, networks, or the clock; instantiate one per
// symbol. A future network handler can wrap this exact interface directly.
class MatchingEngine {
public:
    // Consumer for the audit/replay stream. Called once per Fill, at the same
    // point the Fill is added to the SubmitResult. Default: no-op.
    using FillSink = std::function<void(const Fill&)>;

    MatchingEngine();
    explicit MatchingEngine(FillSink on_fill);
    ~MatchingEngine();

    // Move-only: the engine owns a live book that must not be copied.
    MatchingEngine(MatchingEngine&&) noexcept;
    MatchingEngine& operator=(MatchingEngine&&) noexcept;
    MatchingEngine(const MatchingEngine&)            = delete;
    MatchingEngine& operator=(const MatchingEngine&) = delete;

    // Submit an order. The engine assigns the OrderId, matches against the book, rests
    // any limit remainder, and returns the full outcome. Never throws on bad input —
    // invalid requests return status == Rejected.
    SubmitResult submit_order(const OrderRequest& req);

    // Cancel a resting order by id. Returns true iff an order with that id was resting
    // and is now removed; false for unknown / already-filled / already-cancelled ids.
    // Never throws.
    bool cancel_order(OrderId id);

    // Aggregated top-of-book view, up to `depth` levels per side. bids highest-first,
    // asks lowest-first. Default depth: all levels.
    BookSnapshot get_book_snapshot(
        std::size_t depth = std::numeric_limits<std::size_t>::max()) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace exchange
