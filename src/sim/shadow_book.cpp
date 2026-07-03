#include "exchange/sim/shadow_book.hpp"

#include <algorithm>
#include <cassert>

// The two sides are maps with different comparators (bids greater<>, asks
// less<>), so side dispatch happens through generic lambdas rather than a
// ternary -- same layout decision as the real book (D3), same consequence.
namespace exchange::sim {

void ShadowBook::rest(exchange::OrderId id, int owner, exchange::Side side, exchange::Price price,
                      exchange::Qty qty) {
    assert(qty > 0 && "shadow book: resting a non-positive qty");
    if (side == exchange::Side::Buy) {
        bids_[price].push_back(Entry{id, owner, qty});
    } else {
        asks_[price].push_back(Entry{id, owner, qty});
    }
    if (id == 0) {
        ++unknown_id_count_;
    } else {
        locate_[id] = Locator{side, price};
    }
}

template <typename LevelMap>
std::vector<ShadowBook::Fill> ShadowBook::collect_fills(const LevelMap& levels, bool is_market,
                                                        bool buying, exchange::Price limit,
                                                        exchange::Qty qty) {
    std::vector<Fill> fills;
    exchange::Qty remaining = qty;
    for (const auto& [price, level] : levels) {
        if (remaining <= 0) break;
        // Inclusive at the touch (D7): a limit exactly at the opposite best
        // trades. Walking asks ascending for a buy / bids descending for a
        // sell, the first non-crossable level ends the walk.
        if (!is_market) {
            if (buying && limit < price) break;
            if (!buying && limit > price) break;
        }
        for (const auto& entry : level) {
            if (remaining <= 0) break;
            const exchange::Qty take = std::min(entry.remaining, remaining);
            fills.push_back(Fill{entry.id, entry.owner, price, take, take == entry.remaining});
            remaining -= take;
        }
    }
    return fills;
}

std::vector<ShadowBook::Fill> ShadowBook::preview(exchange::Side side, exchange::OrderType type,
                                                  exchange::Price price, exchange::Qty qty) const {
    const bool is_market = type == exchange::OrderType::Market;
    return side == exchange::Side::Buy ? collect_fills(asks_, is_market, /*buying=*/true, price, qty)
                                       : collect_fills(bids_, is_market, /*buying=*/false, price, qty);
}

exchange::Qty ShadowBook::apply(exchange::OrderId id, int owner, exchange::Side side,
                                exchange::OrderType type, exchange::Price price, exchange::Qty qty) {
    const std::vector<Fill> fills = preview(side, type, price, qty);

    // Consume the makers exactly as the walk saw them: FIFO from the front of
    // each touched level, best level first.
    exchange::Qty filled = 0;
    auto consume_all = [&](auto& levels_side) {
        for (const auto& fill : fills) {
            filled += fill.qty;
            auto level_it = levels_side.find(fill.price);
            assert(level_it != levels_side.end() && "shadow book: fill against a missing level");
            Level& level = level_it->second;
            assert(!level.empty());
            Entry& front = level.front();
            assert(front.id == fill.maker_id && front.owner == fill.maker_owner);

            if (fill.maker_exhausted) {
                if (front.id == 0) {
                    --unknown_id_count_;
                } else {
                    locate_.erase(front.id);
                }
                level.pop_front();
                if (level.empty()) levels_side.erase(level_it);  // no empty levels, ever (D11)
            } else {
                front.remaining -= fill.qty;
            }
        }
    };
    if (side == exchange::Side::Buy) {
        consume_all(asks_);
    } else {
        consume_all(bids_);
    }

    // Limit remainders rest; market remainders are discarded (D8).
    const exchange::Qty remainder = qty - filled;
    if (type == exchange::OrderType::Limit && remainder > 0) {
        rest(id, owner, side, price, remainder);
        return remainder;
    }
    return 0;
}

bool ShadowBook::cancel(exchange::OrderId id) {
    auto it = locate_.find(id);
    if (it == locate_.end()) return false;

    auto erase_from = [&](auto& levels_side) {
        auto level_it = levels_side.find(it->second.price);
        if (level_it == levels_side.end()) return false;
        Level& level = level_it->second;
        for (auto entry = level.begin(); entry != level.end(); ++entry) {
            if (entry->id != id) continue;
            level.erase(entry);
            if (level.empty()) levels_side.erase(level_it);
            locate_.erase(it);
            return true;
        }
        return false;
    };
    return it->second.side == exchange::Side::Buy ? erase_from(bids_) : erase_from(asks_);
}

exchange::Qty ShadowBook::withdraw_owner(int owner) {
    exchange::Qty withdrawn = 0;
    auto sweep = [&](auto& levels_side) {
        for (auto level_it = levels_side.begin(); level_it != levels_side.end();) {
            Level& level = level_it->second;
            for (auto entry = level.begin(); entry != level.end();) {
                if (entry->owner != owner) {
                    ++entry;
                    continue;
                }
                withdrawn += entry->remaining;
                if (entry->id == 0) {
                    --unknown_id_count_;
                } else {
                    locate_.erase(entry->id);
                }
                entry = level.erase(entry);
            }
            level_it = level.empty() ? levels_side.erase(level_it) : std::next(level_it);
        }
    };
    sweep(bids_);
    sweep(asks_);
    return withdrawn;
}

bool ShadowBook::learn_maker_id(exchange::Side side, exchange::Price price, exchange::OrderId id) {
    auto learn_in = [&](auto& levels_side) {
        auto level_it = levels_side.find(price);
        if (level_it == levels_side.end()) return false;
        for (auto& entry : level_it->second) {
            if (entry.id != 0) continue;
            entry.id = id;
            --unknown_id_count_;
            locate_[id] = Locator{side, price};
            return true;
        }
        return false;
    };
    return side == exchange::Side::Buy ? learn_in(bids_) : learn_in(asks_);
}

exchange::Qty ShadowBook::resting_qty(exchange::OrderId id) const {
    auto it = locate_.find(id);
    if (it == locate_.end()) return 0;
    auto find_in = [&](const auto& levels_side) -> exchange::Qty {
        auto level_it = levels_side.find(it->second.price);
        if (level_it == levels_side.end()) return 0;
        for (const auto& entry : level_it->second) {
            if (entry.id == id) return entry.remaining;
        }
        return 0;
    };
    return it->second.side == exchange::Side::Buy ? find_in(bids_) : find_in(asks_);
}

int ShadowBook::owner_of(exchange::OrderId id) const {
    auto it = locate_.find(id);
    if (it == locate_.end()) return kHouseOwner;
    auto find_in = [&](const auto& levels_side) {
        auto level_it = levels_side.find(it->second.price);
        if (level_it == levels_side.end()) return kHouseOwner;
        for (const auto& entry : level_it->second) {
            if (entry.id == id) return entry.owner;
        }
        return kHouseOwner;
    };
    return it->second.side == exchange::Side::Buy ? find_in(bids_) : find_in(asks_);
}

exchange::Price ShadowBook::best_bid() const { return bids_.empty() ? 0 : bids_.begin()->first; }
exchange::Price ShadowBook::best_ask() const { return asks_.empty() ? 0 : asks_.begin()->first; }

exchange::Qty ShadowBook::best_bid_qty() const {
    if (bids_.empty()) return 0;
    exchange::Qty total = 0;
    for (const auto& entry : bids_.begin()->second) total += entry.remaining;
    return total;
}

exchange::Qty ShadowBook::best_ask_qty() const {
    if (asks_.empty()) return 0;
    exchange::Qty total = 0;
    for (const auto& entry : asks_.begin()->second) total += entry.remaining;
    return total;
}

}  // namespace exchange::sim
