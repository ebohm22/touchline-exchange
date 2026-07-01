// Full end-to-end market-data specification: a standalone ExchangeServer
// with both the order-entry (TCP+JSON) and market-data (WebSocket) stacks
// running together, driven from genuinely separate client connections. This
// is the capstone proof of the phase: identical multi-subscriber ordering,
// an accurate late-subscriber snapshot with a gap-free incremental stream,
// multi-symbol isolation, and a slow subscriber that gets disconnected
// without affecting anyone else or the matching path.

#include <atomic>
#include <chrono>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>

#include "exchange/server/exchange_server.hpp"
#include "../support/test_tcp_client.hpp"

using namespace exchange::server;
using namespace exchange::server::test_support;

namespace {

std::string write_registry(const std::string& name, const std::vector<std::string>& symbols) {
    std::string path = "test_integration_marketdata_registry_" + name + ".json";
    std::ofstream out(path);
    out << R"({"symbols":[)";
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (i > 0) out << ",";
        out << "\"" << symbols[i] << "\"";
    }
    out << "]}";
    return path;
}

class RunningExchangeServer {
public:
    explicit RunningExchangeServer(ExchangeServerConfig config) : server_(std::move(config)) {
        thread_ = std::thread([this] { server_.run(); });
    }
    ~RunningExchangeServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }
    unsigned short port() const { return server_.port(); }
    unsigned short market_data_port() const { return server_.market_data_port(); }

private:
    ExchangeServer server_;
    std::thread thread_;
};

// A tiny synchronous WebSocket test client. Test-only -- never linked into
// the server binary. receive_buffer_size (if given) shrinks this socket's OS
// receive buffer -- modern auto-tuned buffers otherwise let a peer's
// async_write complete into its own local send buffer almost instantly
// regardless of how slowly THIS side drains it, so a "slow consumer" test
// needs an artificially small receive window to reliably backpressure the
// sender within a reasonable amount of test data.
class TestWsClient {
public:
    explicit TestWsClient(boost::asio::io_context& io, unsigned short port, int receive_buffer_size = -1)
        : ws_(io) {
        auto& socket = ws_.next_layer();
        socket.open(boost::asio::ip::tcp::v4());
        if (receive_buffer_size > 0) {
            socket.set_option(boost::asio::socket_base::receive_buffer_size(receive_buffer_size));
        }
        socket.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));
        ws_.handshake("localhost", "/");
    }

    void send(const std::string& json) { ws_.write(boost::asio::buffer(json)); }

    std::string read() {
        boost::beast::flat_buffer buffer;
        ws_.read(buffer);
        return boost::beast::buffers_to_string(buffer.data());
    }

    // Non-throwing variant: false means the read failed (e.g. the server
    // closed the connection) rather than hanging or throwing.
    bool try_read(std::string& out) {
        boost::beast::flat_buffer buffer;
        boost::beast::error_code ec;
        ws_.read(buffer, ec);
        if (ec) return false;
        out = boost::beast::buffers_to_string(buffer.data());
        return true;
    }

private:
    boost::beast::websocket::stream<boost::asio::ip::tcp::socket> ws_;
};

}  // namespace

TEST_CASE("01 two simultaneous subscribers receive an identical, correctly-ordered stream",
          "[marketdata-integration]") {
    auto registry_path = write_registry("dual_sub", {"ACME"});
    RunningExchangeServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 2});

    boost::asio::io_context ws_io_1, ws_io_2;
    TestWsClient sub1(ws_io_1, server.market_data_port());
    TestWsClient sub2(ws_io_2, server.market_data_port());
    sub1.send(R"({"type":"subscribe","symbol":"ACME"})");
    sub2.send(R"({"type":"subscribe","symbol":"ACME"})");
    REQUIRE(sub1.read().find(R"("type":"snapshot")") != std::string::npos);
    REQUIRE(sub2.read().find(R"("type":"snapshot")") != std::string::npos);

    asio::io_context tcp_io_1, tcp_io_2;
    TestTcpClient seller(tcp_io_1, server.port());
    TestTcpClient buyer(tcp_io_2, server.port());
    seller.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"sell","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(seller.read_line().find("ack") != std::string::npos);
    buyer.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(buyer.read_line().find("ack") != std::string::npos);

    // Both subscribers must see the exact same events in the exact same
    // order: the resting book_update, then the trade, then the
    // depleted-level book_update.
    for (int i = 0; i < 3; ++i) {
        auto e1 = sub1.read();
        auto e2 = sub2.read();
        REQUIRE(e1 == e2);
    }
}

TEST_CASE("02 a late subscriber gets an accurate snapshot and a gap-free incremental stream",
          "[marketdata-integration]") {
    auto registry_path = write_registry("late_sub", {"ACME"});
    RunningExchangeServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 1});

    asio::io_context tcp_io;
    TestTcpClient trader(tcp_io, server.port());
    trader.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(trader.read_line().find("ack") != std::string::npos);

    boost::asio::io_context ws_io;
    TestWsClient late_sub(ws_io, server.market_data_port());
    late_sub.send(R"({"type":"subscribe","symbol":"ACME"})");
    auto snapshot_line = late_sub.read();
    REQUIRE(snapshot_line.find(R"("sequence":1)") != std::string::npos);
    REQUIRE(snapshot_line.find(R"("bids":[[10000,5]])") != std::string::npos);

    trader.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"sell","price":10000,"qty":5,"order_type":"limit"})");
    REQUIRE(trader.read_line().find("ack") != std::string::npos);

    // The next two live events (trade, then level-removed) must carry
    // sequence 2 and 3 -- exactly snapshot-sequence + 1, + 2, no gap.
    REQUIRE(late_sub.read().find(R"("sequence":2)") != std::string::npos);
    REQUIRE(late_sub.read().find(R"("sequence":3)") != std::string::npos);
}

TEST_CASE("03 a subscriber to symbol A receives nothing when symbol B trades", "[marketdata-integration]") {
    auto registry_path = write_registry("isolation", {"A", "B"});
    RunningExchangeServer server(ExchangeServerConfig{registry_path, 0, 0, 0, 2});

    boost::asio::io_context ws_io;
    TestWsClient sub_a(ws_io, server.market_data_port());
    sub_a.send(R"({"type":"subscribe","symbol":"A"})");
    REQUIRE(sub_a.read().find(R"("symbol":"A")") != std::string::npos);

    asio::io_context tcp_io;
    TestTcpClient trader(tcp_io, server.port());
    trader.send_line(R"({"type":"new_order","symbol":"B","side":"buy","price":5000,"qty":1,"order_type":"limit"})");
    REQUIRE(trader.read_line().find("ack") != std::string::npos);

    // Confirm A's subscriber is still alive and sees only ITS OWN symbol's
    // activity, never B's -- trade on A next and check that's the very next
    // (and only intervening) message.
    trader.send_line(R"({"type":"new_order","symbol":"A","side":"buy","price":6000,"qty":1,"order_type":"limit"})");
    REQUIRE(trader.read_line().find("ack") != std::string::npos);

    auto next = sub_a.read();
    REQUIRE(next.find(R"("symbol":"A")") != std::string::npos);
    REQUIRE(next.find(R"("price":6000)") != std::string::npos);
}

TEST_CASE("04 a subscriber whose queue overflows is disconnected, and the server stays healthy afterward",
          "[marketdata-integration]") {
    // Genuine OS-level backpressure (a client that reads slowly, or never at
    // all) turns out not to be reliably triggerable in this environment:
    // Beast's client-side read() eagerly drains whatever the kernel has
    // buffered into its own userspace buffer regardless of how slowly or
    // rarely the *application* calls read(), and loopback OS socket buffers
    // auto-tune generously (hundreds of KB to MB+, confirmed) besides. A
    // flood of separately-resting orders was tried too, one publish() per
    // actor-message-loop iteration -- but that turns overflow into a race
    // between the actor's publish rate and the connection's write-completion
    // rate, and empirically that race resolves differently under plain
    // Debug/ASan than under ThreadSanitizer (whose instrumentation overhead
    // is not uniform across threads), so a fixed order count tuned for one
    // configuration isn't reliable on another.
    //
    // A single order that CROSSES many resting orders sidesteps that race
    // entirely: SymbolEngineActor::handle_submit publishes one event per
    // fill in a tight loop with no blocking call in between (see
    // symbol_engine_actor.cpp) -- so the second publish() of the burst is
    // always racing a network write that hasn't even been posted yet,
    // independent of absolute thread speed or scheduler/sanitizer overhead.
    // That's what reliably overflows a capacity-1 queue on every
    // configuration.
    constexpr int kRestingOrders = 200;
    auto registry_path = write_registry("overflow_sub", {"ACME"});
    ExchangeServerConfig config{registry_path, 0, 0, 0, 2};
    config.market_data_queue_capacity = 1;  // tiny: overflows on the second event of any burst
    RunningExchangeServer server(config);

    asio::io_context tcp_io;
    TestTcpClient trader(tcp_io, server.port());

    // Build a deep resting ask book before anyone subscribes to market data
    // -- these book_updates are setup noise, never observed by overflow_sub.
    // Acks are read concurrently (required, not optional -- see the load-
    // smoke test's own comment on why send-then-read-later risks a TCP
    // flow-control deadlock).
    {
        std::vector<std::string> acks;
        std::string ack_error;
        std::thread ack_reader([&] {
            try {
                for (int i = 0; i < kRestingOrders; ++i) acks.push_back(trader.read_line());
            } catch (const std::exception& e) {
                ack_error = e.what();
            }
        });
        for (int i = 0; i < kRestingOrders; ++i) {
            trader.send_line(R"({"type":"new_order","symbol":"ACME","side":"sell","price":)" +
                              std::to_string(10001 + i) + R"(,"qty":1,"order_type":"limit"})");
        }
        ack_reader.join();
        INFO("ack_error: " << ack_error);
        REQUIRE(acks.size() == static_cast<std::size_t>(kRestingOrders));
    }

    boost::asio::io_context overflow_io;
    TestWsClient overflow_sub(overflow_io, server.market_data_port());
    overflow_sub.send(R"({"type":"subscribe","symbol":"ACME"})");
    REQUIRE(overflow_sub.read().find(R"("type":"snapshot")") != std::string::npos);

    // One marketable order sweeps every resting ask in a single match pass:
    // kRestingOrders trade events, then kRestingOrders book_update events
    // (one per touched price level), all published back-to-back before this
    // connection's write-strand gets a chance to run even once.
    trader.send_line(R"({"type":"new_order","symbol":"ACME","side":"buy","price":0,"qty":)" +
                      std::to_string(kRestingOrders) + R"(,"order_type":"market"})");
    REQUIRE(trader.read_line().find("ack") != std::string::npos);
    // trader is both the sweep's session and every resting order's session
    // (one connection did all the submitting above), so each of the
    // kRestingOrders fills sends a fill notification to trader twice --
    // once as the resting side, once as the incoming side (fills are never
    // aggregated). Drain all of them now so a later read on this
    // connection can't pick up this backlog instead of what it's actually
    // waiting for.
    for (int i = 0; i < 2 * kRestingOrders; ++i) trader.read_line();

    // overflow_sub's queue should have overflowed and disconnected it during
    // that single burst above -- but whatever was already buffered before
    // the disconnect is still readable, so draining through it is expected,
    // not a sign anything is wrong. Bounding the drain is safe (not an
    // arbitrary timeout): the burst never publishes more than
    // 2*kRestingOrders events, so a still-connected overflow_sub is
    // guaranteed to either produce one of those or -- if genuinely
    // disconnected -- an error, within that many calls; it can never block
    // forever.
    bool overflow_sub_disconnected = false;
    std::string discard;
    for (int attempt = 0; attempt < 2 * kRestingOrders && !overflow_sub_disconnected; ++attempt) {
        if (!overflow_sub.try_read(discard)) overflow_sub_disconnected = true;
    }
    REQUIRE(overflow_sub_disconnected);

    // The server itself must still be fully functional afterward: a fresh
    // subscriber connects, gets an accurate snapshot, and sees a live event
    // -- proving the earlier overflow/disconnect didn't corrupt or wedge
    // anything shared (the actor, the publisher, the acceptor).
    // kRestingOrders resting book_updates, then the sweep's kRestingOrders
    // trades and kRestingOrders book_updates.
    int sequence_after_sweep = 3 * kRestingOrders;
    boost::asio::io_context fresh_io;
    TestWsClient fresh_sub(fresh_io, server.market_data_port());
    fresh_sub.send(R"({"type":"subscribe","symbol":"ACME"})");
    auto snapshot = fresh_sub.read();
    REQUIRE(snapshot.find(R"("type":"snapshot")") != std::string::npos);
    REQUIRE(snapshot.find(R"("sequence":)" + std::to_string(sequence_after_sweep)) != std::string::npos);

    trader.send_line(
        R"({"type":"new_order","symbol":"ACME","side":"sell","price":99999,"qty":1,"order_type":"limit"})");
    REQUIRE(trader.read_line().find("ack") != std::string::npos);
    auto live = fresh_sub.read();
    REQUIRE(live.find(R"("type":"book_update")") != std::string::npos);
    REQUIRE(live.find(R"("sequence":)" + std::to_string(sequence_after_sweep + 1)) != std::string::npos);
}
