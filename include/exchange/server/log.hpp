#pragma once

#include <iostream>
#include <mutex>
#include <string_view>

#include "exchange/types.hpp"

namespace exchange::server {

// Minimal per-order lifecycle logging to stderr -- not a logging framework,
// just enough to see what happened and to make backpressure warnings
// observable. Thread-safe: called from any actor or I/O thread.
inline void log_event(std::string_view stage, exchange::OrderId order_id, std::string_view detail = {}) {
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    std::cerr << "[order " << order_id << "] " << stage;
    if (!detail.empty()) std::cerr << ": " << detail;
    std::cerr << "\n";
}

}  // namespace exchange::server
