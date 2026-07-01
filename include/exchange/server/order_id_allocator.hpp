#pragma once

#include <atomic>
#include <cstdint>

#include "exchange/types.hpp"

namespace exchange::server {

// One global, router-owned id source: a single atomic counter shared across
// all symbols, so ids are unique system-wide. This is a distinct sequence
// from each MatchingEngine's own per-symbol monotonic id -- see
// SymbolEngineActor's router-id <-> engine-id translation map for how the
// two are reconciled.
class OrderIdAllocator {
public:
    exchange::OrderId next() {
        return counter_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

private:
    std::atomic<std::uint64_t> counter_{0};
};

}  // namespace exchange::server
