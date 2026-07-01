// A long-running, single-threaded replay loop with no benchmark framework
// around it -- a clean target for a sampling profiler (macOS `sample` /
// `xctrace`) to attribute where match-path time actually goes.
// Usage: replay_driver [rounds]

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

#include "exchange/matching_engine.hpp"
#include "replay.hpp"
#include "session.hpp"

int main(int argc, char** argv) {
    int rounds = argc > 1 ? std::atoi(argv[1]) : 200;

    std::vector<bench::Action> actions;
    try {
        actions = bench::read_session(BENCH_SESSION_FILE);
    } catch (...) {
        actions = bench::generate_session(0xC0FFEEULL, 200'000);
    }

    std::uint64_t sink = 0;
    std::uint64_t submits = 0;
    auto start = std::chrono::steady_clock::now();
    for (int r = 0; r < rounds; ++r) {
        exchange::MatchingEngine engine;
        bench::ReplayStats st = bench::replay(engine, actions);
        sink += st.checksum;
        submits += st.submits;
    }
    auto end = std::chrono::steady_clock::now();

    double secs = std::chrono::duration<double>(end - start).count();
    std::cerr << "replayed " << submits << " submits in " << secs << " s = "
              << (static_cast<double>(submits) / secs) / 1e6 << " M orders/s (sink=" << sink << ")\n";
    return 0;
}
