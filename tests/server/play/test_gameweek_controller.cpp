// Phase 13's pacing state machine (plan 2.3/2.4/3.3), driven directly at the
// controller level: the human owns every transition out of a trading window,
// bots trade live inside one, a human's orders reach the real engine through
// the ordinary gateway path, and a resolve runs the full verified chain
// (lock -> results -> reaction -> payout -> liquidation-check -> boundary).
//
// The lock-step protocol's continuous verification applies throughout: any
// shadow-book or dividend-oracle divergence caused by the human participant
// would throw and fail these tests loudly.

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "exchange/observer/season_recording.hpp"
#include "exchange/sim/gameweek_controller.hpp"
#include "exchange/sim/season_simulator.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

constexpr Cents kHumanCash = 200'000;  // the fixed £2,000 onboarding grant

// Same six-club world the season-simulator capstone uses, capped short.
SeasonConfig play_config(std::uint64_t seed, std::size_t bots, std::uint32_t gameweeks) {
    SeasonConfig config;
    config.clubs = {
        ClubConfig{"AAA", "Alpha", 84, 50'000},   ClubConfig{"BBB", "Beta", 70, 40'000},
        ClubConfig{"CCC", "Gamma", 58, 35'000},   ClubConfig{"DDD", "Delta", 48, 30'000},
        ClubConfig{"EEE", "Epsilon", 36, 25'000}, ClubConfig{"FFF", "Zeta", 22, 20'000},
    };
    config.seed = seed;
    config.bot_count = bots;
    config.max_gameweeks = gameweeks;
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 2;
    config.io_threads = 2;
    config.listing.share_divisor = 200;
    return config;
}

GameweekControllerConfig fast_pace() {
    GameweekControllerConfig config;
    config.cadence_ms = 10;  // bot rounds tick fast so tests don't wait
    config.human_starting_cash = kHumanCash;
    return config;
}

template <typename Pred>
bool wait_until(Pred pred, int timeout_ms = 10'000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

}  // namespace

TEST_CASE("registration grants exactly the fixed onboarding cash", "[play]") {
    SeasonSimulator sim(play_config(/*seed=*/42, /*bots=*/4, /*gameweeks=*/1));
    GameweekController controller(sim, fast_pace());
    controller.start();

    const auto joined = controller.join("alice");
    REQUIRE(joined.ok);
    REQUIRE(joined.account_id != NO_ACCOUNT);
    CHECK(joined.starting_cash == kHumanCash);

    const nlohmann::json state = controller.state(joined.account_id);
    REQUIRE(state.contains("portfolio"));
    CHECK(state["portfolio"]["cash"].get<Cents>() == kHumanCash);
    CHECK(state["portfolio"]["net_worth"].get<Cents>() == kHumanCash);
    CHECK(state["phase"] == "pre_season");

    controller.stop();
}

TEST_CASE("the season never leaves a trading window without an explicit advance", "[play]") {
    exchange::observer::SeasonRecording recording;
    SeasonConfig config = play_config(/*seed=*/42, /*bots=*/4, /*gameweeks=*/2);
    config.recording = &recording;
    SeasonSimulator sim(config);
    GameweekController controller(sim, fast_pace());
    controller.start();

    const auto joined = controller.join("alice");
    REQUIRE(joined.ok);

    // Nothing moves in PRE_SEASON until the human starts the season.
    CHECK(controller.phase() == SeasonPhase::PreSeason);
    auto advanced = controller.advance();
    REQUIRE(advanced.ok);
    CHECK(advanced.phase == SeasonPhase::TradingWindow);
    CHECK(advanced.gameweek == 1);

    // Bots trade live inside the open window (plan 2.4): the recording grows
    // with real verified trades while the human does nothing at all.
    const std::uint64_t before = recording.latest_sequence();
    CHECK(wait_until([&] { return recording.latest_sequence() > before + 5; }));

    // ... and however long the window stays open, the season does not move.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(controller.phase() == SeasonPhase::TradingWindow);
    const nlohmann::json state = controller.state(joined.account_id);
    CHECK(state["gameweek"].get<std::uint32_t>() == 1);

    // The explicit advance resolves gameweek 1 and opens gameweek 2.
    advanced = controller.advance();
    REQUIRE(advanced.ok);
    CHECK(advanced.phase == SeasonPhase::TradingWindow);
    CHECK(advanced.gameweek == 2);
    REQUIRE_FALSE(advanced.resolved.is_null());
    CHECK(advanced.resolved["gameweek"].get<std::uint32_t>() == 1);
    CHECK(advanced.resolved["results"].size() == 3);  // six clubs = three fixtures

    controller.stop();
}

TEST_CASE("human orders trade through the real engine, only inside a window", "[play]") {
    SeasonSimulator sim(play_config(/*seed=*/7, /*bots=*/4, /*gameweeks=*/1));
    GameweekController controller(sim, fast_pace());
    controller.start();

    const auto joined = controller.join("alice");
    REQUIRE(joined.ok);

    OrderIntent intent;
    intent.symbol = "AAA";
    intent.side = exchange::Side::Buy;
    intent.qty = 2;

    // Outside a window: rejected with a phase error, never routed.
    {
        intent.limit_price = 100;
        const auto outcome = controller.submit(joined.account_id, intent);
        CHECK_FALSE(outcome.ok);
        CHECK(outcome.error == "market_closed");
    }

    REQUIRE(controller.advance().ok);  // open gameweek 1

    // Inside the window: a marketable buy at the last price crosses the
    // house's IPO ask (or a bot's better offer) and fills through the same
    // gateway/custody path as everyone else.
    nlohmann::json state = controller.state(joined.account_id);
    const auto last = state["prices"]["AAA"].get<exchange::Price>();
    intent.limit_price = last;
    const auto outcome = controller.submit(joined.account_id, intent);
    REQUIRE(outcome.ok);
    REQUIRE(outcome.result.accepted);
    CHECK(outcome.result.filled + outcome.result.rested == 2);

    state = controller.state(joined.account_id);
    if (outcome.result.filled > 0) {
        // The ledger's authoritative view reflects the fill: shares held,
        // cash down by exactly the fill notional (no economy fee configured).
        Cents expected_cash = kHumanCash - outcome.result.notional;
        CHECK(state["portfolio"]["cash"].get<Cents>() == expected_cash);
        bool found = false;
        for (const auto& row : state["portfolio"]["positions"]) {
            if (row["symbol"] == "AAA") {
                found = true;
                CHECK(row["qty"].get<Shares>() == outcome.result.filled);
            }
        }
        CHECK(found);
    }

    // A sell of shares the human doesn't hold is a friendly reject (no margin
    // configured), not a season abort.
    OrderIntent oversell;
    oversell.symbol = "BBB";
    oversell.side = exchange::Side::Sell;
    oversell.limit_price = last;
    oversell.qty = 1;
    const auto rejected = controller.submit(joined.account_id, oversell);
    REQUIRE(rejected.ok);
    CHECK_FALSE(rejected.result.accepted);
    CHECK(rejected.result.reject_reason == "insufficient_shares");

    controller.stop();
}

TEST_CASE("a mini human-played season: dividends, leaderboard, completion", "[play][capstone]") {
    SeasonSimulator sim(play_config(/*seed=*/42, /*bots=*/4, /*gameweeks=*/2));
    GameweekController controller(sim, fast_pace());
    controller.start();

    const auto joined = controller.join("alice");
    REQUIRE(joined.ok);
    REQUIRE(controller.advance().ok);  // open gameweek 1

    // Hold one share of every club through the lock, so the record-date
    // snapshot owes the human a strictly positive dividend for any gameweek
    // in which any club scores/wins.
    nlohmann::json state = controller.state(joined.account_id);
    Cents spent = 0;
    for (const std::string symbol : {"AAA", "BBB", "CCC", "DDD", "EEE", "FFF"}) {
        OrderIntent intent;
        intent.symbol = symbol;
        intent.side = exchange::Side::Buy;
        intent.limit_price = state["prices"][symbol].get<exchange::Price>();
        intent.qty = 1;
        const auto outcome = controller.submit(joined.account_id, intent);
        REQUIRE(outcome.ok);
        REQUIRE(outcome.result.accepted);
        REQUIRE(outcome.result.filled == 1);  // opening books always have the house ask
        spent += outcome.result.notional;
    }
    state = controller.state(joined.account_id);
    REQUIRE(state["portfolio"]["cash"].get<Cents>() == kHumanCash - spent);

    // Resolve gameweek 1: the human's dividend was verified against the
    // independent oracle inside the resolve; here we check it reached the
    // result view and the ledger.
    const auto first = controller.advance();
    REQUIRE(first.ok);
    const Cents dividend =
        first.resolved["human_dividends"][std::to_string(joined.account_id)].get<Cents>();
    CHECK(dividend > 0);  // holds every club, so some winner paid
    state = controller.state(joined.account_id);
    CHECK(state["last_dividend"].get<Cents>() == dividend);

    // Resolve gameweek 2: the season completes and cannot advance further.
    const auto second = controller.advance();
    REQUIRE(second.ok);
    CHECK(second.phase == SeasonPhase::SeasonComplete);
    const auto refused = controller.advance();
    CHECK_FALSE(refused.ok);
    CHECK(refused.error == "season_complete");

    // The human competes on the same leaderboard as the bots, and their net
    // worth is exactly the ledger's cash + holdings at final prices.
    state = controller.state(joined.account_id);
    REQUIRE(state["leaderboard"].size() == 5);  // 4 bots + the human
    bool found = false;
    for (const auto& row : state["leaderboard"]) {
        if (row["you"].get<bool>()) {
            found = true;
            CHECK(row["account_id"].get<AccountId>() == joined.account_id);
            CHECK(row["net_worth"].get<Cents>() == state["portfolio"]["net_worth"].get<Cents>());
        }
    }
    CHECK(found);

    controller.stop();
}
