// Records a deterministic order session to a file, once, so the microbenchmark
// and the end-to-end load client replay the exact same input on every run.
// Usage: record_session [out_path] [count] [seed]

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>

#include "session.hpp"

int main(int argc, char** argv) {
    std::string out = argc > 1 ? argv[1] : "session.orders";
    std::size_t count = argc > 2 ? static_cast<std::size_t>(std::strtoull(argv[2], nullptr, 10)) : 200'000;
    std::uint64_t seed = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 0xC0FFEEULL;

    auto actions = bench::generate_session(seed, count);
    bench::write_session(out, actions);

    std::size_t cancels = 0, markets = 0;
    for (const auto& a : actions) {
        if (a.is_cancel) ++cancels;
        else if (a.req.type == exchange::OrderType::Market) ++markets;
    }
    std::cout << "wrote " << actions.size() << " actions to " << out << " (seed=" << seed << ", "
              << cancels << " cancels, " << markets << " market orders)\n";
    return 0;
}
