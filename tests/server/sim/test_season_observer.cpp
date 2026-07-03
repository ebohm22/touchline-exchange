// Capstone (plan 2.6): the season recording, taken from the lock-step
// harness's verified observation points during a REAL simulated season, is
// (a) CORRECT -- pure projections over it reproduce, to the cent, what the
// live custody ledger and leaderboard actually said at every gameweek
// boundary and after relegation settlement (the cross-check against ground
// truth, success criterion 2); (b) DETERMINISTIC -- the same seed reproduces
// the recording and its JSONL file byte for byte; (c) TRANSPORT-COMPLETE -- a
// dashboard subscribed over the observer WebSocket during the run receives
// exactly the full recording, and a reloaded JSONL file projects identically
// (live and replay are the same data, plan 2.5 / success criterion 3).

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/observer/projections.hpp"
#include "exchange/observer/season_event_codec.hpp"
#include "exchange/observer/season_recording.hpp"
#include "exchange/server/observer/observer_server.hpp"
#include "exchange/sim/gateway_client.hpp"
#include "exchange/sim/season_simulator.hpp"

using namespace exchange::custody;
using namespace exchange::sim;
namespace observer = exchange::observer;

namespace {

// Same six-club, ten-gameweek economy as the season-simulator capstone.
SeasonConfig test_config(std::uint64_t seed, std::size_t bots) {
    SeasonConfig config;
    config.clubs = {
        ClubConfig{"AAA", "Alpha", 84, 50'000},   ClubConfig{"BBB", "Beta", 70, 40'000},
        ClubConfig{"CCC", "Gamma", 58, 35'000},   ClubConfig{"DDD", "Delta", 48, 30'000},
        ClubConfig{"EEE", "Epsilon", 36, 25'000}, ClubConfig{"FFF", "Zeta", 22, 20'000},
    };
    config.seed = seed;
    config.bot_count = bots;
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 2;
    config.io_threads = 2;
    config.listing.share_divisor = 200;
    return config;
}

std::string temp_path(const char* name) {
    return std::string(std::getenv("TMPDIR") != nullptr ? std::getenv("TMPDIR") : "/tmp") + "/" + name;
}

std::string file_contents(const std::string& path) {
    std::ifstream in(path);
    REQUIRE(in.is_open());
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// Flatten a projected holdings matrix into custody::Position rows, sorted the
// way the harness sorts its ledger truth: directly comparable.
std::vector<Position> as_position_rows(const observer::HoldingsMatrix& holdings) {
    std::vector<Position> rows;
    for (const auto& [account, by_symbol] : holdings) {
        for (const auto& [symbol, qty] : by_symbol) rows.push_back(Position{account, symbol, qty});
    }
    return rows;  // maps iterate ordered: already (account, symbol)-sorted
}

}  // namespace

TEST_CASE("01 projections over the recording match the real ledger at every boundary",
          "[observer][capstone]") {
    observer::SeasonRecording recording;
    std::vector<LedgerTruth> truths;
    SeasonConfig config = test_config(/*seed=*/7, /*bots=*/8);
    config.recording = &recording;
    config.ledger_truths = &truths;

    const SeasonReport report = SeasonSimulator(config).run();

    // One truth per settled gameweek plus the post-relegation final state.
    REQUIRE(truths.size() == report.gameweeks_played + 1);
    REQUIRE(truths.back().after_relegation);

    for (const LedgerTruth& truth : truths) {
        INFO("gameweek " << truth.gameweek << (truth.after_relegation ? " (after relegation)" : ""));

        // Leaderboard: the production SeasonController computation vs the
        // pure projection, compared per account (production tie order is
        // unspecified).
        const auto projected_rows = observer::compute_leaderboard(recording, truth.sequence);
        REQUIRE(projected_rows.size() == truth.leaderboard.size());
        std::map<AccountId, Cents> projected_net;
        for (const auto& row : projected_rows) projected_net[row.account_id] = row.net_worth;
        for (const auto& entry : truth.leaderboard) {
            INFO("account " << entry.id << " (" << entry.broker_name << ")");
            REQUIRE(projected_net.count(entry.id) == 1);
            REQUIRE(projected_net.at(entry.id) == entry.net_worth);
        }

        // Holdings: every nonzero position, house included, share for share.
        REQUIRE(as_position_rows(observer::compute_holdings(recording, truth.sequence)) ==
                truth.positions);

        // Cash: every account, house included, to the cent.
        const auto projected_cash = observer::compute_cash(recording, truth.sequence);
        for (const auto& [account, cents] : truth.cash) {
            INFO("account " << account);
            REQUIRE(projected_cash.count(account) == 1);
            REQUIRE(projected_cash.at(account) == cents);
        }
    }

    // The recording and the season report describe the same season.
    const auto latest = recording.latest_sequence();
    REQUIRE(observer::gameweek_boundaries(recording, latest).size() == report.gameweeks_played);
    const auto all_trades = observer::trade_tape(recording, latest, recording.size());
    REQUIRE(all_trades.size() == report.total_trades);
    Cents recorded_dividends = 0;
    recording.visit_up_to(latest, [&recorded_dividends](const observer::SeasonEvent& event) {
        if (event.type == observer::SeasonEventType::Dividend) {
            recorded_dividends += event.amount.value_or(0);
        }
    });
    REQUIRE(recorded_dividends == report.total_dividends);
}

TEST_CASE("02 the same seed reproduces the recording and its JSONL file byte for byte",
          "[observer][capstone]") {
    const std::string first_path = temp_path("observer_capstone_first.jsonl");
    const std::string second_path = temp_path("observer_capstone_second.jsonl");

    observer::SeasonRecording first;
    REQUIRE(first.open_jsonl_sink(first_path));
    SeasonConfig first_config = test_config(/*seed=*/11, /*bots=*/6);
    first_config.recording = &first;
    SeasonSimulator(first_config).run();
    first.close_jsonl_sink();

    observer::SeasonRecording second;
    REQUIRE(second.open_jsonl_sink(second_path));
    SeasonConfig second_config = test_config(/*seed=*/11, /*bots=*/6);
    second_config.recording = &second;
    SeasonSimulator(second_config).run();
    second.close_jsonl_sink();

    REQUIRE(first.size() > 0);
    REQUIRE(first.events_from(1, first.size()) == second.events_from(1, second.size()));
    REQUIRE(file_contents(first_path) == file_contents(second_path));
    std::remove(first_path.c_str());
    std::remove(second_path.c_str());
}

TEST_CASE("03 a live observer receives exactly the full season, and the reloaded file projects "
          "identically",
          "[observer][capstone]") {
    const std::string path = temp_path("observer_capstone_reload.jsonl");
    observer::SeasonRecording recording;
    REQUIRE(recording.open_jsonl_sink(path));

    exchange::server::observer::ObserverServer feed(
        exchange::server::observer::ObserverServerConfig{/*port=*/0, /*io_thread_count=*/2,
                                                         /*batch_size=*/64},
        recording);
    std::thread feed_thread([&feed] { feed.run(); });

    // A dashboard-shaped subscriber, connected BEFORE the season starts,
    // reading on its own thread exactly as a browser would. No Catch2
    // assertions on this thread -- they are not thread-safe; problems are
    // recorded and REQUIREd from the main thread after the join.
    std::mutex mutex;
    std::condition_variable received_cv;
    std::vector<observer::SeasonEvent> received;
    std::string reader_error;
    boost::asio::io_context client_io;
    GatewayBotClient client(client_io, feed.port());
    std::thread reader([&] {
        try {
            while (true) {
                const nlohmann::json frame = client.recv();
                std::lock_guard<std::mutex> lock(mutex);
                if (frame.value("type", std::string()) != "events" || !frame.contains("events")) {
                    reader_error = "unexpected frame: " + frame.dump();
                    received_cv.notify_all();
                    return;
                }
                for (const auto& j : frame.at("events")) {
                    auto event = observer::season_event_from_json(j);
                    if (!event.has_value()) {
                        reader_error = "unparseable event: " + j.dump();
                        received_cv.notify_all();
                        return;
                    }
                    received.push_back(std::move(*event));
                }
                received_cv.notify_all();
            }
        } catch (const std::exception&) {
            // Server shut down: the season is over and everything was read.
        }
    });

    SeasonConfig config = test_config(/*seed=*/23, /*bots=*/6);
    config.recording = &recording;
    const SeasonReport report = SeasonSimulator(config).run();
    recording.close_jsonl_sink();
    REQUIRE(report.gameweeks_played > 0);

    // Wait (a real happens-before wait, not a timeout) until the subscriber
    // has drained the whole recording, then stop the feed and join.
    const std::uint64_t expected = recording.latest_sequence();
    {
        std::unique_lock<std::mutex> lock(mutex);
        received_cv.wait(lock,
                         [&] { return !reader_error.empty() || received.size() >= expected; });
    }
    feed.stop();
    feed_thread.join();
    reader.join();

    INFO(reader_error);
    REQUIRE(reader_error.empty());
    REQUIRE(received.size() == expected);
    REQUIRE(received == recording.events_from(1, recording.size()));

    // Reload the JSONL file: same events, and -- projections being pure
    // functions of the data -- identical leaderboard/holdings at every T.
    std::ifstream in(path);
    const auto reloaded_events = observer::read_season_events_jsonl(in);
    REQUIRE(reloaded_events.has_value());
    REQUIRE(*reloaded_events == recording.events_from(1, recording.size()));

    const observer::SeasonRecording reloaded(*reloaded_events);
    REQUIRE(observer::compute_leaderboard(reloaded, expected) ==
            observer::compute_leaderboard(recording, expected));
    REQUIRE(observer::compute_holdings(reloaded, expected) ==
            observer::compute_holdings(recording, expected));
    const auto markers = observer::gameweek_boundaries(reloaded, expected);
    REQUIRE(markers.size() == report.gameweeks_played);
    REQUIRE(observer::compute_leaderboard(reloaded, markers.front().sequence) ==
            observer::compute_leaderboard(recording, markers.front().sequence));
    std::remove(path.c_str());
}
