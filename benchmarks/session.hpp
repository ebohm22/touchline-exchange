#pragma once

#include <cstdint>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "exchange/order_request.hpp"
#include "exchange/types.hpp"

// A recorded, replayable order session. The generator is fully deterministic
// (fixed seed, ranged draws taken directly off mt19937_64 so no dependence on
// a library's distribution internals), so the SAME sequence replays every run
// -- that is what makes before/after optimization comparisons apples-to-apples
// rather than noise. The file format is a plain, human-inspectable text stream
// so the recorded session is a concrete, checked-in artifact.
namespace bench {

// One replay step: either a new order, or a cancel that refers back to an
// earlier step's order by its 0-based step index (the replayer maps that index
// to the engine-assigned id it saw when it submitted that step). A cancel of an
// order that already filled or was already cancelled is a valid no-op -- that's
// realistic order flow, not an error.
struct Action {
    bool                   is_cancel = false;
    exchange::OrderRequest req{};      // meaningful when !is_cancel
    std::size_t            cancel_ref = 0;  // meaningful when is_cancel
};

namespace detail {

// Ranged draw in [lo, hi] taken straight off the generator's raw output, so the
// sequence is reproducible independent of any std::*_distribution internals.
inline std::uint64_t draw(std::mt19937_64& rng, std::uint64_t lo, std::uint64_t hi) {
    return lo + rng() % (hi - lo + 1);
}

}  // namespace detail

// Builds a realistic single-symbol flow around a slowly drifting mid: mostly
// passive limit orders that build depth near the touch, a meaningful fraction
// of marketable orders that cross and generate trades (exercising the match
// loop, not just resting), and periodic cancels. Deterministic in `seed`.
inline std::vector<Action> generate_session(std::uint64_t seed, std::size_t count) {
    using namespace exchange;
    std::mt19937_64 rng(seed);

    std::vector<Action> actions;
    actions.reserve(count);

    std::int64_t mid = 100'000;                 // reference price in ticks
    std::vector<std::size_t> restable;          // step indices of likely-resting orders
    restable.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        // ~8% cancels once there is something plausibly resting to cancel.
        if (!restable.empty() && detail::draw(rng, 0, 99) < 8) {
            std::size_t pick = detail::draw(rng, 0, restable.size() - 1);
            actions.push_back(Action{true, OrderRequest{}, restable[pick]});
            continue;
        }

        // Occasional bounded random walk of the mid, so the touch moves and the
        // book doesn't grow without bound at a single price.
        if (detail::draw(rng, 0, 3) == 0) {
            mid += static_cast<std::int64_t>(detail::draw(rng, 0, 2)) - 1;  // -1, 0, or +1
            if (mid < 50'000) mid = 50'000;
            if (mid > 150'000) mid = 150'000;
        }

        const Side side = detail::draw(rng, 0, 1) ? Side::Buy : Side::Sell;
        const Qty  qty  = static_cast<Qty>(detail::draw(rng, 1, 100));
        const std::uint64_t roll = detail::draw(rng, 0, 99);

        Action a;
        a.is_cancel = false;
        if (roll < 12) {
            // Pure market order: crosses whatever is there.
            a.req = OrderRequest{side, OrderType::Market, 0, qty};
        } else if (roll < 40) {
            // Aggressive (marketable) limit: priced through the mid so it tends
            // to cross the opposite side.
            const std::int64_t px =
                side == Side::Buy ? mid + static_cast<std::int64_t>(detail::draw(rng, 0, 8))
                                  : mid - static_cast<std::int64_t>(detail::draw(rng, 0, 8));
            a.req = OrderRequest{side, OrderType::Limit, px < 1 ? 1 : px, qty};
        } else {
            // Passive limit: rests near the touch, building depth.
            const std::int64_t off = static_cast<std::int64_t>(detail::draw(rng, 1, 25));
            const std::int64_t px  = side == Side::Buy ? mid - off : mid + off;
            a.req = OrderRequest{side, OrderType::Limit, px < 1 ? 1 : px, qty};
            restable.push_back(i);
        }
        actions.push_back(a);
    }
    return actions;
}

inline void write_session(const std::string& path, const std::vector<Action>& actions) {
    std::ofstream out(path);
    if (!out) throw std::runtime_error("cannot open session file for writing: " + path);
    out << actions.size() << "\n";
    for (const auto& a : actions) {
        if (a.is_cancel) {
            out << "C " << a.cancel_ref << "\n";
        } else {
            out << "N " << (a.req.side == exchange::Side::Buy ? 'B' : 'S') << ' '
                << (a.req.type == exchange::OrderType::Limit ? 'L' : 'M') << ' ' << a.req.price << ' '
                << a.req.qty << "\n";
        }
    }
}

inline std::vector<Action> read_session(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open session file for reading: " + path);
    std::size_t n = 0;
    in >> n;
    std::vector<Action> actions;
    actions.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        char op = 0;
        in >> op;
        if (op == 'C') {
            Action a;
            a.is_cancel = true;
            in >> a.cancel_ref;
            actions.push_back(a);
        } else {
            char s = 0, t = 0;
            std::int64_t price = 0, qty = 0;
            in >> s >> t >> price >> qty;
            Action a;
            a.is_cancel = false;
            a.req = exchange::OrderRequest{s == 'B' ? exchange::Side::Buy : exchange::Side::Sell,
                                           t == 'L' ? exchange::OrderType::Limit : exchange::OrderType::Market,
                                           price, qty};
            actions.push_back(a);
        }
    }
    return actions;
}

}  // namespace bench
