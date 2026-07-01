#pragma once

#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string_view>

#include "exchange/types.hpp"

namespace exchange::server {

// Whether per-order lifecycle logging is emitted. Off unless the environment
// variable EXCHANGE_LOG is set to a non-empty, non-"0" value, read exactly once
// at first use. This is a verbosity level, not a correctness feature: the log
// is observational only (nothing reads it back), and every event is emitted on
// a hot path -- one locked, synchronous stderr write per received/acked/filled
// event, per fill. Profiling a networked load showed those writes dominating
// the server's active CPU (the matching itself was a rounding error), so the
// default hot path must not pay for them. Set EXCHANGE_LOG=1 to see the
// lifecycle stream (e.g. for manual protocol verification).
inline bool logging_enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("EXCHANGE_LOG");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

// Thread-safe: called from any actor or I/O thread. When logging is disabled
// (the default) this is a single predicted branch -- no lock, no formatting, no
// syscall.
inline void log_event(std::string_view stage, exchange::OrderId order_id, std::string_view detail = {}) {
    if (!logging_enabled()) return;
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    std::cerr << "[order " << order_id << "] " << stage;
    if (!detail.empty()) std::cerr << ": " << detail;
    std::cerr << "\n";
}

}  // namespace exchange::server
