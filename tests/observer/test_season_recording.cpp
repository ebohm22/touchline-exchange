// SeasonRecording specification: an append-only log that assigns contiguous
// sequence numbers, serves arbitrary slices (the observer feed's catch-up
// read), notifies listeners outside its lock, and writes through to a JSONL
// file that reloads into an identical recording (plan 2.1 / 5.2).

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "exchange/observer/season_event_codec.hpp"
#include "exchange/observer/season_recording.hpp"

using namespace exchange::observer;

namespace {

SeasonEvent boundary(std::uint32_t gameweek) { return gameweek_boundary_event(1'000 + gameweek, gameweek); }

std::string temp_path(const char* name) {
    return std::string(std::getenv("TMPDIR") != nullptr ? std::getenv("TMPDIR") : "/tmp") + "/" + name;
}

}  // namespace

TEST_CASE("01 append assigns contiguous 1-based sequences", "[observer][recording]") {
    SeasonRecording recording;
    REQUIRE(recording.latest_sequence() == 0);
    REQUIRE(recording.append(boundary(1)) == 1);
    REQUIRE(recording.append(boundary(2)) == 2);
    REQUIRE(recording.append(boundary(3)) == 3);
    REQUIRE(recording.latest_sequence() == 3);
    REQUIRE(recording.size() == 3);
}

TEST_CASE("02 events_from serves exact slices from any starting point", "[observer][recording]") {
    SeasonRecording recording;
    for (std::uint32_t gw = 1; gw <= 5; ++gw) recording.append(boundary(gw));

    const auto middle = recording.events_from(2, 2);
    REQUIRE(middle.size() == 2);
    REQUIRE(middle[0].sequence == 2);
    REQUIRE(middle[1].sequence == 3);

    const auto tail = recording.events_from(5, 100);
    REQUIRE(tail.size() == 1);
    REQUIRE(tail[0].sequence == 5);

    REQUIRE(recording.events_from(6, 100).empty());   // past the end: caught up
    REQUIRE(recording.events_from(1, 0).empty());     // zero-count ask
    REQUIRE(recording.events_from(0, 1).size() == 1); // 0 normalises to "from the start"
}

TEST_CASE("03 listeners hear every append until removed", "[observer][recording]") {
    SeasonRecording recording;
    std::vector<std::uint64_t> heard;
    const auto id = recording.add_listener([&heard](std::uint64_t seq) { heard.push_back(seq); });

    recording.append(boundary(1));
    recording.append(boundary(2));
    REQUIRE(heard == std::vector<std::uint64_t>{1, 2});

    recording.remove_listener(id);
    recording.append(boundary(3));
    REQUIRE(heard == std::vector<std::uint64_t>{1, 2});
}

TEST_CASE("04 a listener may read the recording from inside its callback", "[observer][recording]") {
    SeasonRecording recording;
    std::vector<std::size_t> sizes_seen;
    recording.add_listener([&](std::uint64_t) { sizes_seen.push_back(recording.size()); });
    recording.append(boundary(1));
    recording.append(boundary(2));
    REQUIRE(sizes_seen == std::vector<std::size_t>{1, 2});
}

TEST_CASE("05 the JSONL sink writes through and reloads identically", "[observer][recording]") {
    const std::string path = temp_path("observer_recording_roundtrip.jsonl");
    SeasonRecording recording;
    recording.append(boundary(1));  // before the sink opens: back-filled
    REQUIRE(recording.open_jsonl_sink(path));
    recording.append(boundary(2));
    recording.append(boundary(3));
    recording.close_jsonl_sink();

    std::ifstream in(path);
    REQUIRE(in.is_open());
    const auto reloaded_events = read_season_events_jsonl(in);
    REQUIRE(reloaded_events.has_value());
    REQUIRE(reloaded_events->size() == 3);

    const SeasonRecording reloaded(*reloaded_events);
    REQUIRE(reloaded.latest_sequence() == 3);
    REQUIRE(reloaded.events_from(1, 100) == recording.events_from(1, 100));
    std::remove(path.c_str());
}

TEST_CASE("06 visit_up_to walks exactly the first T events in order", "[observer][recording]") {
    SeasonRecording recording;
    for (std::uint32_t gw = 1; gw <= 4; ++gw) recording.append(boundary(gw));

    std::vector<std::uint64_t> seen;
    recording.visit_up_to(2, [&seen](const SeasonEvent& event) { seen.push_back(event.sequence); });
    REQUIRE(seen == std::vector<std::uint64_t>{1, 2});

    seen.clear();
    recording.visit_up_to(100, [&seen](const SeasonEvent& event) { seen.push_back(event.sequence); });
    REQUIRE(seen == std::vector<std::uint64_t>{1, 2, 3, 4});
}
