// End-to-end load test B: a real client process firing the recorded session at
// a running server over a real TCP connection, measuring request->ack
// round-trip latency (closed loop: one order outstanding at a time) and the
// achieved end-to-end order rate. This measures the whole system -- the
// per-symbol actor queueing and the publish path -- not just the algorithmic
// core, and the gap to the microbenchmark is the networking/concurrency
// overhead.
//
// Usage: load_client [host] [port] [symbol]

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include <asio.hpp>

#include "session.hpp"

namespace {

std::string new_order_line(const std::string& symbol, const exchange::OrderRequest& r) {
    std::string s = "{\"type\":\"new_order\",\"symbol\":\"";
    s += symbol;
    s += "\",\"side\":\"";
    s += (r.side == exchange::Side::Buy ? "buy" : "sell");
    s += "\",\"order_type\":\"";
    s += (r.type == exchange::OrderType::Limit ? "limit" : "market");
    s += "\",\"price\":" + std::to_string(r.price);
    s += ",\"qty\":" + std::to_string(r.qty) + "}\n";
    return s;
}

std::string cancel_line(const std::string& symbol, std::uint64_t order_id) {
    return "{\"type\":\"cancel\",\"symbol\":\"" + symbol + "\",\"order_id\":" + std::to_string(order_id) + "}\n";
}

// Extract an integer field value like "order_id":123 from a response line.
std::uint64_t field_u64(const std::string& line, const std::string& key) {
    auto pos = line.find("\"" + key + "\":");
    if (pos == std::string::npos) return 0;
    pos += key.size() + 3;
    std::uint64_t v = 0;
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
        v = v * 10 + static_cast<std::uint64_t>(line[pos] - '0');
        ++pos;
    }
    return v;
}

double percentile(const std::vector<double>& sorted_us, double p) {
    if (sorted_us.empty()) return 0.0;
    std::size_t idx = static_cast<std::size_t>(p / 100.0 * (sorted_us.size() - 1));
    return sorted_us[idx];
}

}  // namespace

int main(int argc, char** argv) {
    std::string host = argc > 1 ? argv[1] : "127.0.0.1";
    std::string port = argc > 2 ? argv[2] : "9000";
    std::string symbol = argc > 3 ? argv[3] : "ALPHA";

    std::vector<bench::Action> actions;
    try {
        actions = bench::read_session(BENCH_SESSION_FILE);
    } catch (...) {
        actions = bench::generate_session(0xC0FFEEULL, 200'000);
    }

    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    asio::ip::tcp::resolver resolver(io);
    asio::connect(sock, resolver.resolve(host, port));

    asio::streambuf buf;
    auto read_line = [&](std::string& out) {
        asio::read_until(sock, buf, '\n');
        std::istream is(&buf);
        std::getline(is, out);
    };

    std::vector<double> latencies_us;
    latencies_us.reserve(actions.size());
    std::vector<std::uint64_t> id_by_step(actions.size(), 0);

    auto wall_start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const bench::Action& a = actions[i];
        if (a.is_cancel) {
            std::uint64_t id = a.cancel_ref < id_by_step.size() ? id_by_step[a.cancel_ref] : 0;
            if (id != 0) asio::write(sock, asio::buffer(cancel_line(symbol, id)));  // no reply expected
            continue;
        }

        std::string line = new_order_line(symbol, a.req);
        auto t0 = std::chrono::steady_clock::now();
        asio::write(sock, asio::buffer(line));

        // Read until this order's ack/reject; drain any pending fills in between
        // (they belong to earlier orders and arrive before the next ack).
        std::string resp;
        for (;;) {
            read_line(resp);
            if (resp.find("\"type\":\"ack\"") != std::string::npos) {
                id_by_step[i] = field_u64(resp, "order_id");
                break;
            }
            if (resp.find("\"type\":\"reject\"") != std::string::npos) break;
            // otherwise a fill line -> drain and keep reading
        }
        auto t1 = std::chrono::steady_clock::now();
        latencies_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    auto wall_end = std::chrono::steady_clock::now();

    std::sort(latencies_us.begin(), latencies_us.end());
    double wall = std::chrono::duration<double>(wall_end - wall_start).count();
    double sum = 0;
    for (double v : latencies_us) sum += v;

    std::printf("end-to-end over TCP (%s:%s, symbol=%s)\n", host.c_str(), port.c_str(), symbol.c_str());
    std::printf("  orders (acked):   %zu\n", latencies_us.size());
    std::printf("  wall:             %.3f s\n", wall);
    std::printf("  throughput:       %.0f orders/s (closed loop, one outstanding)\n",
                static_cast<double>(latencies_us.size()) / wall);
    std::printf("  latency mean:     %.2f us\n", latencies_us.empty() ? 0.0 : sum / latencies_us.size());
    std::printf("  latency p50:      %.2f us\n", percentile(latencies_us, 50));
    std::printf("  latency p90:      %.2f us\n", percentile(latencies_us, 90));
    std::printf("  latency p99:      %.2f us\n", percentile(latencies_us, 99));
    std::printf("  latency p999:     %.2f us\n", percentile(latencies_us, 99.9));
    std::printf("  latency max:      %.2f us\n", latencies_us.empty() ? 0.0 : latencies_us.back());
    return 0;
}
