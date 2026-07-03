// ObserverServer integration specification (plan 2.3 / 2.6): a spectator
// WebSocket subscriber receives the ENTIRE recording from sequence 1 --
// whatever existed before it connected, then live appends, gap-free, with no
// separate snapshot protocol -- and the feed is read-only: any inbound frame
// closes that subscriber without disturbing the recording or anyone else.
//
// The client is the sim's own GatewayBotClient: a plain blocking Beast WS
// client. Every read below is an exact expected count -- no sleeps, no
// timeouts-as-synchronization (same discipline as the season harness).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "exchange/observer/season_event_codec.hpp"
#include "exchange/observer/season_recording.hpp"
#include "exchange/server/observer/observer_server.hpp"
#include "exchange/sim/gateway_client.hpp"

using namespace exchange;
using exchange::observer::SeasonEvent;
using exchange::observer::SeasonRecording;
using exchange::server::observer::ObserverServer;
using exchange::server::observer::ObserverServerConfig;

namespace {

// Run the blocking server on its own thread; stop + join on scope exit.
struct RunningServer {
    explicit RunningServer(SeasonRecording& recording, std::size_t batch_size = 256)
        : server(ObserverServerConfig{/*port=*/0, /*io_thread_count=*/2, batch_size}, recording),
          thread([this] { server.run(); }) {}
    ~RunningServer() {
        server.stop();
        if (thread.joinable()) thread.join();
    }
    ObserverServer server;
    std::thread thread;
};

// Drain "events" frames until exactly `expected` events have arrived.
std::vector<SeasonEvent> read_events(sim::GatewayBotClient& client, std::size_t expected) {
    std::vector<SeasonEvent> events;
    while (events.size() < expected) {
        const nlohmann::json frame = client.expect("events", "observer feed");
        REQUIRE(frame.contains("events"));
        for (const auto& j : frame.at("events")) {
            auto event = observer::season_event_from_json(j);
            REQUIRE(event.has_value());
            events.push_back(std::move(*event));
        }
    }
    REQUIRE(events.size() == expected);  // frames never over-deliver past an exact count
    return events;
}

void require_contiguous_from_one(const std::vector<SeasonEvent>& events) {
    std::uint64_t expected_seq = 1;
    for (const SeasonEvent& event : events) REQUIRE(event.sequence == expected_seq++);
}

}  // namespace

TEST_CASE("01 a late subscriber catches up from sequence 1 and then tails live appends",
          "[observer][server]") {
    SeasonRecording recording;
    for (std::uint32_t gw = 1; gw <= 5; ++gw) {
        recording.append(observer::gameweek_boundary_event(1'000 + gw, gw));
    }

    RunningServer running(recording);
    boost::asio::io_context io;
    sim::GatewayBotClient client(io, running.server.port());

    const auto catch_up = read_events(client, 5);  // pre-connect history, no snapshot protocol
    require_contiguous_from_one(catch_up);
    REQUIRE(catch_up[4].gameweek == 5);

    for (std::uint32_t gw = 6; gw <= 8; ++gw) {
        recording.append(observer::gameweek_boundary_event(1'000 + gw, gw));
    }
    const auto live = read_events(client, 3);
    REQUIRE(live[0].sequence == 6);
    REQUIRE(live[2].sequence == 8);
    client.close();
}

TEST_CASE("02 small batches still deliver the full stream in order", "[observer][server]") {
    SeasonRecording recording;
    for (std::uint32_t gw = 1; gw <= 10; ++gw) {
        recording.append(observer::gameweek_boundary_event(1'000 + gw, gw));
    }

    RunningServer running(recording, /*batch_size=*/3);  // forces multiple frames
    boost::asio::io_context io;
    sim::GatewayBotClient client(io, running.server.port());

    require_contiguous_from_one(read_events(client, 10));
    client.close();
}

TEST_CASE("03 two subscribers each receive the full stream independently", "[observer][server]") {
    SeasonRecording recording;
    recording.append(observer::gameweek_boundary_event(1'001, 1));

    RunningServer running(recording);
    boost::asio::io_context io;
    sim::GatewayBotClient first(io, running.server.port());
    sim::GatewayBotClient second(io, running.server.port());

    require_contiguous_from_one(read_events(first, 1));
    require_contiguous_from_one(read_events(second, 1));

    recording.append(observer::gameweek_boundary_event(1'002, 2));
    REQUIRE(read_events(first, 1)[0].sequence == 2);
    REQUIRE(read_events(second, 1)[0].sequence == 2);
    first.close();
    second.close();
}

TEST_CASE("04 the feed is read-only: any inbound frame closes that subscriber only",
          "[observer][server]") {
    SeasonRecording recording;
    recording.append(observer::gameweek_boundary_event(1'001, 1));

    RunningServer running(recording);
    boost::asio::io_context io;
    sim::GatewayBotClient watcher(io, running.server.port());
    sim::GatewayBotClient intruder(io, running.server.port());
    read_events(watcher, 1);
    read_events(intruder, 1);

    // An order-shaped message -- the strongest thing a client could try.
    intruder.send({{"type", "new_order"},
                   {"symbol", "AAA"},
                   {"side", "buy"},
                   {"order_type", "limit"},
                   {"price", 100},
                   {"qty", 1}});
    // The server closes the intruder without replying: the next read fails.
    bool closed = false;
    try {
        (void)intruder.recv();
    } catch (const std::exception&) {
        closed = true;
    }
    REQUIRE(closed);

    // Nothing was mutated and nobody else was disturbed: the recording still
    // holds exactly one event, and the well-behaved watcher still tails.
    REQUIRE(recording.size() == 1);
    recording.append(observer::gameweek_boundary_event(1'002, 2));
    REQUIRE(read_events(watcher, 1)[0].sequence == 2);
    watcher.close();
}

TEST_CASE("05 stopping the server closes subscribers cleanly mid-stream", "[observer][server]") {
    SeasonRecording recording;
    recording.append(observer::gameweek_boundary_event(1'001, 1));

    auto running = std::make_unique<RunningServer>(recording);
    boost::asio::io_context io;
    sim::GatewayBotClient client(io, running->server.port());
    read_events(client, 1);

    running.reset();  // stop() + join: must not hang on the live subscriber

    bool closed = false;
    try {
        (void)client.recv();
    } catch (const std::exception&) {
        closed = true;
    }
    REQUIRE(closed);
}
