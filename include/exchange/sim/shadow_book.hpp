#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "exchange/types.hpp"

// A pure, single-symbol reference model of the engine's matching semantics
// (CLAUDE.md D2-D8: price-time priority, inclusive crossing at the touch,
// trade price = the resting order's price, market remainders discarded). The
// season harness keeps one per symbol and runs every order through it BEFORE
// the real exchange, for two reasons:
//
//   1. Exactness: preview() tells the harness precisely which fills the real
//      engine will produce, so every socket read is an exact, blocking,
//      timeout-free read -- the mechanism behind byte-for-byte reproducible
//      seasons on a genuinely multi-threaded server.
//   2. Verification: any divergence between a predicted and an actual fill
//      fails the run loudly -- every simulated season doubles as a
//      differential test of the whole order path.
//
// The harness knows every order in the system (bots are lock-stepped; the
// house's IPO ask is seeded from listing config), which is what makes a
// faithful mirror possible. House orders enter with an unknown wire id (the
// harness never sees the house's acks) and the id is learned from the first
// fill's counterparty field.
namespace exchange::sim {

// Owner tag for shadow orders: bots are >= 0 (fleet index), the house is -1,
// the market maker is -2, the liquidation executor is -3.
// A liquidation order's resting window (if any remainder isn't immediately
// filled) never outlives the single lock-step action that placed it -- the
// harness cancels any remainder before returning control -- so no other
// participant should ever actually observe this tag as a fill's maker_owner;
// it exists so a violation of that invariant fails loudly instead of being
// silently misattributed to the house.
inline constexpr int kHouseOwner = -1;
inline constexpr int kMarketMakerOwner = -2;
inline constexpr int kLiquidatorOwner = -3;
// Human players (Phase 13) grow DOWNWARD from here: human k owns tag
// kFirstHumanOwner - k, so any owner <= kFirstHumanOwner is a human and the
// range never collides with a future one-off special participant tag.
inline constexpr int kFirstHumanOwner = -4;
inline constexpr bool is_human_owner(int owner) { return owner <= kFirstHumanOwner; }
inline constexpr std::size_t human_index_of(int owner) {
    return static_cast<std::size_t>(kFirstHumanOwner - owner);
}
inline constexpr int human_owner_tag(std::size_t index) {
    return kFirstHumanOwner - static_cast<int>(index);
}

class ShadowBook {
public:
    struct Fill {
        exchange::OrderId maker_id;  // 0 == not yet learned (house inventory)
        int maker_owner;
        exchange::Price price;  // always the maker's price
        exchange::Qty qty;
        bool maker_exhausted;  // maker fully consumed by this fill

        friend bool operator==(const Fill&, const Fill&) = default;
    };

    // Rest an order directly (no matching) -- seeding the house's IPO ask.
    void rest(exchange::OrderId id, int owner, exchange::Side side, exchange::Price price,
              exchange::Qty qty);

    // The fills an incoming order would produce right now. Pure; no mutation.
    std::vector<Fill> preview(exchange::Side side, exchange::OrderType type, exchange::Price price,
                              exchange::Qty qty) const;

    // Commit an accepted order: consume makers exactly as preview() said and
    // rest any limit remainder under `id`/`owner`. Returns the rested qty
    // (0 for fully-filled limits and always for markets -- remainders discard).
    exchange::Qty apply(exchange::OrderId id, int owner, exchange::Side side, exchange::OrderType type,
                        exchange::Price price, exchange::Qty qty);

    // Remove a resting order. Returns false if it is not resting (the harness
    // treats that as a protocol bug -- it only cancels live orders).
    bool cancel(exchange::OrderId id);

    // Remove EVERY resting order owned by `owner` (whether its wire id has been
    // learned or is still unknown), returning the total qty withdrawn. Used to
    // pull the underwriter's whole ask when it reprices or retires its
    // inventory -- the one owner whose order may still carry an unknown id.
    exchange::Qty withdraw_owner(int owner);

    // Assign the wire id learned from a fill's counterparty field to the one
    // not-yet-identified maker at (side, price). Returns false if none exists.
    bool learn_maker_id(exchange::Side side, exchange::Price price, exchange::OrderId id);

    bool is_resting(exchange::OrderId id) const { return locate_.count(id) != 0; }
    exchange::Qty resting_qty(exchange::OrderId id) const;
    int owner_of(exchange::OrderId id) const;  // kHouseOwner if unknown/house

    std::size_t resting_order_count() const { return locate_.size() + unknown_id_count_; }
    exchange::Price best_bid() const;  // 0 == empty side
    exchange::Price best_ask() const;
    // Aggregate resting qty at the best level (0 == empty side) -- the same
    // per-level aggregate the public market-data feed publishes, exposed so the
    // harness can hand participants an honest top-of-book observation.
    exchange::Qty best_bid_qty() const;
    exchange::Qty best_ask_qty() const;

private:
    struct Entry {
        exchange::OrderId id;  // 0 == unknown (house)
        int owner;
        exchange::Qty remaining;
    };
    using Level = std::list<Entry>;

    // The read-only match walk both preview() and apply() share: visiting
    // makers best-price-first then FIFO needs no mutation because each maker
    // is consumed at most once per incoming order.
    template <typename LevelMap>
    static std::vector<Fill> collect_fills(const LevelMap& levels, bool is_market, bool buying,
                                           exchange::Price limit, exchange::Qty qty);

    // Bids highest-first, asks lowest-first -- same shape as the real book.
    std::map<exchange::Price, Level, std::greater<exchange::Price>> bids_;
    std::map<exchange::Price, Level, std::less<exchange::Price>> asks_;
    struct Locator {
        exchange::Side side;
        exchange::Price price;
    };
    std::unordered_map<exchange::OrderId, Locator> locate_;
    std::size_t unknown_id_count_ = 0;
};

}  // namespace exchange::sim
