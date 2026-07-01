#pragma once

#include <cstdint>
#include <vector>

#include "exchange/matching_engine.hpp"
#include "exchange/types.hpp"
#include "session.hpp"

namespace bench {

struct ReplayStats {
    std::uint64_t submits = 0;
    std::uint64_t cancels = 0;
    std::uint64_t fills = 0;
    std::uint64_t checksum = 0;  // consumed by the caller so the work can't be optimized away
};

// Replays a recorded session against a single engine. Cancels reference an
// earlier step by index; we map that to the id the engine actually assigned
// when the step was submitted (0 / no-op if that step was itself a cancel,
// rejected, or already gone).
inline ReplayStats replay(exchange::MatchingEngine& engine, const std::vector<Action>& actions) {
    ReplayStats st;
    std::vector<exchange::OrderId> id_by_step(actions.size(), exchange::NO_ORDER_ID);

    for (std::size_t i = 0; i < actions.size(); ++i) {
        const Action& a = actions[i];
        if (a.is_cancel) {
            ++st.cancels;
            exchange::OrderId id =
                a.cancel_ref < id_by_step.size() ? id_by_step[a.cancel_ref] : exchange::NO_ORDER_ID;
            if (id != exchange::NO_ORDER_ID) st.checksum += engine.cancel_order(id) ? 1u : 0u;
        } else {
            exchange::SubmitResult r = engine.submit_order(a.req);
            id_by_step[i] = r.id;
            ++st.submits;
            st.fills += r.fills.size();
            st.checksum += r.fills.size() + static_cast<std::uint64_t>(r.status) + r.id;
        }
    }
    return st;
}

}  // namespace bench
