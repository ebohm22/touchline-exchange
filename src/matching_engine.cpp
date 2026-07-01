// Core price-time-priority matching engine (Phase 1).
//
// The book is fully private here — the header exposes only the narrow interface
// (PImpl).

#include "exchange/matching_engine.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

namespace exchange {

namespace {

// The engine's internal order. Unlike OrderRequest it carries the engine-assigned
// id and the original quantity; `qty` is the remaining quantity and mutates as the
// order fills. No timestamp: time priority is structural — list FIFO + the
// monotonic id.
struct Order {
    OrderId   id;
    Side      side;
    OrderType type;
    Price     price;
    Qty       qty;
    Qty       original_qty;
};

// Each price level is a std::list so node addresses/iterators stay stable, which is
// what makes O(1) cancel-by-id and in-loop references safe. A std::deque or
// std::vector here would invalidate handles on middle-erase/reallocation.
using Level = std::list<Order>;

// Where a resting order lives, for O(1) cancellation. Side + Price find the
// owning map and level; the list iterator does the O(1) erase.
struct Locator {
    Side            side;
    Price           price;
    Level::iterator it;
};

}  // namespace

struct MatchingEngine::Impl {
    // Highest bid first, lowest ask first — begin() is always the best level.
    std::map<Price, Level, std::greater<Price>> bids;
    std::map<Price, Level, std::less<Price>>    asks;

    // OrderId -> where it rests. Holds an entry for EXACTLY the resting orders.
    std::unordered_map<OrderId, Locator> id_index;

    FillSink      on_fill;                    // audit/replay sink; may be empty
    OrderId       next_id       = 1;          // 0 is NO_ORDER_ID
    std::uint64_t next_fill_seq = 1;

    RejectReason validate(const OrderRequest& req) const;
    bool         crosses(const Order& in, Price best_opposite) const;
    void         rest(const Order& o);
    BookSnapshot snapshot(std::size_t depth) const;

    // Match `in` against the opposite book, appending fills and feeding the sink.
    // Templated because bids/asks have different comparator types.
    template <class OppBook>
    void match(Order& in, OppBook& opposite, std::vector<Fill>& fills);
};

RejectReason MatchingEngine::Impl::validate(const OrderRequest& req) const {
    if (req.side != Side::Buy && req.side != Side::Sell) return RejectReason::BadSide;
    if (req.type != OrderType::Limit && req.type != OrderType::Market)
        return RejectReason::UnknownType;
    if (req.qty <= 0 || req.qty > MAX_QTY) return RejectReason::BadQty;
    // Market price is ignored and deliberately NOT validated.
    if (req.type == OrderType::Limit && (req.price <= 0 || req.price > MAX_PRICE))
        return RejectReason::BadPrice;
    return RejectReason::None;
}

bool MatchingEngine::Impl::crosses(const Order& in, Price best_opposite) const {
    if (in.type == OrderType::Market) return true;  // any non-empty opposite side
    return in.side == Side::Buy ? in.price >= best_opposite   // inclusive at the touch
                                : in.price <= best_opposite;
}

template <class OppBook>
void MatchingEngine::Impl::match(Order& in, OppBook& opposite, std::vector<Fill>& fills) {
    while (in.qty > 0 && !opposite.empty()) {
        auto best = opposite.begin();          // best price level
        if (!crosses(in, best->first)) break;  // no more matches possible; stop

        Level& level = best->second;
        // Every order at this level shares its price, so all cross if the level does.
        while (in.qty > 0 && !level.empty()) {
            Order& resting = level.front();     // stable reference into the list node
            const Qty traded = std::min(in.qty, resting.qty);

            const Fill f{resting.id, in.id, in.side, resting.price, traded,
                         next_fill_seq++};       // trade price == maker price
            fills.push_back(f);
            if (on_fill) on_fill(f);             // same point feeds the audit sink

            in.qty -= traded;
            resting.qty -= traded;
            if (resting.qty == 0) {
                id_index.erase(resting.id);      // keep the index == resting set
                level.pop_front();               // `resting` is now dangling; unused below
            }
        }
        if (level.empty()) opposite.erase(best); // never leave an empty level
    }
}

void MatchingEngine::Impl::rest(const Order& o) {
    assert(o.type == OrderType::Limit && o.qty > 0);  // no market order ever rests
    if (o.side == Side::Buy) {
        Level& level = bids[o.price];
        level.push_back(o);
        id_index[o.id] = Locator{Side::Buy, o.price, std::prev(level.end())};
    } else {
        Level& level = asks[o.price];
        level.push_back(o);
        id_index[o.id] = Locator{Side::Sell, o.price, std::prev(level.end())};
    }
}

BookSnapshot MatchingEngine::Impl::snapshot(std::size_t depth) const {
    BookSnapshot snap;
    std::size_t n = 0;
    for (const auto& [price, level] : bids) {  // already highest-first
        if (n >= depth) break;
        ++n;
        Qty agg = 0;
        for (const auto& o : level) agg += o.qty;
        snap.bids.push_back(PriceLevel{price, agg, static_cast<std::uint32_t>(level.size())});
    }
    n = 0;
    for (const auto& [price, level] : asks) {  // already lowest-first
        if (n >= depth) break;
        ++n;
        Qty agg = 0;
        for (const auto& o : level) agg += o.qty;
        snap.asks.push_back(PriceLevel{price, agg, static_cast<std::uint32_t>(level.size())});
    }
    return snap;
}

// --- Public interface --------------------------------------------------------

MatchingEngine::MatchingEngine() : impl_(std::make_unique<Impl>()) {}

MatchingEngine::MatchingEngine(FillSink on_fill) : impl_(std::make_unique<Impl>()) {
    impl_->on_fill = std::move(on_fill);
}

MatchingEngine::~MatchingEngine() = default;
MatchingEngine::MatchingEngine(MatchingEngine&&) noexcept            = default;
MatchingEngine& MatchingEngine::operator=(MatchingEngine&&) noexcept = default;

SubmitResult MatchingEngine::submit_order(const OrderRequest& req) {
    const RejectReason rr = impl_->validate(req);
    if (rr != RejectReason::None)
        return SubmitResult{OrderStatus::Rejected, NO_ORDER_ID, {}, rr, 0};

    Order in{impl_->next_id++, req.side, req.type, req.price, req.qty, req.qty};

    std::vector<Fill> fills;
    if (req.side == Side::Buy) impl_->match(in, impl_->asks, fills);
    else                       impl_->match(in, impl_->bids, fills);

    Qty resting_qty = 0;
    if (in.qty > 0 && in.type == OrderType::Limit) {
        impl_->rest(in);            // rest the limit remainder
        resting_qty = in.qty;
    }
    // A market remainder is discarded — a market order has no price to rest at.

    const Qty filled = in.original_qty - in.qty;
    OrderStatus status;
    if (filled == 0)          status = OrderStatus::Accepted;         // rested / no liquidity
    else if (in.qty == 0)     status = OrderStatus::Filled;
    else                      status = OrderStatus::PartiallyFilled;

    return SubmitResult{status, in.id, std::move(fills), RejectReason::None, resting_qty};
}

bool MatchingEngine::cancel_order(OrderId id) {
    const auto entry = impl_->id_index.find(id);
    if (entry == impl_->id_index.end()) return false;  // unknown / filled / cancelled

    const Locator loc = entry->second;
    if (loc.side == Side::Buy) {
        const auto level = impl_->bids.find(loc.price);
        level->second.erase(loc.it);
        if (level->second.empty()) impl_->bids.erase(level);
    } else {
        const auto level = impl_->asks.find(loc.price);
        level->second.erase(loc.it);
        if (level->second.empty()) impl_->asks.erase(level);
    }
    impl_->id_index.erase(entry);
    return true;
}

BookSnapshot MatchingEngine::get_book_snapshot(std::size_t depth) const {
    return impl_->snapshot(depth);
}

}  // namespace exchange
