// Strategy archetypes (plan 2.3): each policy's core heuristic pinned in
// isolation, plus the fleet builder that scales "a handful of archetypes" to
// any bot count via parameter randomization (plan 3.5).

#include <random>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/sim/archetypes.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

MarketObservation obs(const Symbol& symbol, exchange::Price last, exchange::Price fair,
                      double recent_return = 0.0) {
    MarketObservation o;
    o.symbol = symbol;
    o.last_trade = last;
    o.fair_value = fair;
    o.recent_return = recent_return;
    return o;
}

AccountView rich_account(Cents cash = 1'000'000) {
    AccountView account;
    account.cash = cash;
    return account;
}

TickContext tick(std::int64_t t = 0) {
    TickContext ctx;
    ctx.tick = t;
    return ctx;
}

std::mt19937_64 rng_for_test(std::uint64_t seed = 7) { return std::mt19937_64(seed); }

}  // namespace

TEST_CASE("fundamentalist buys under fair value and sells above it, at its fair price", "[sim][policy]") {
    FundamentalistParams params;
    params.conviction = 0.05;
    FundamentalistPolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.positions["OVR"] = 50;

    // UND trades 10% under this bot's fair value; OVR trades 10% over it.
    auto decision = policy.decide(tick(), {obs("UND", 1'000, 1'100), obs("OVR", 1'000, 900)}, account, rng);

    REQUIRE(decision.orders.size() == 2);
    CHECK(decision.orders[0].symbol == "UND");
    CHECK(decision.orders[0].side == exchange::Side::Buy);
    CHECK(decision.orders[0].limit_price == 1'100);  // pays up to its own fair value
    CHECK(decision.orders[0].qty >= 1);
    CHECK(decision.orders[1].symbol == "OVR");
    CHECK(decision.orders[1].side == exchange::Side::Sell);
    CHECK(decision.orders[1].limit_price == 900);
    CHECK(decision.orders[1].qty <= 50);
}

TEST_CASE("fundamentalist stays put inside its conviction band", "[sim][policy]") {
    FundamentalistParams params;
    params.conviction = 0.05;
    FundamentalistPolicy policy(params);
    auto rng = rng_for_test();
    AccountView account = rich_account();

    auto decision = policy.decide(tick(), {obs("FLT", 1'000, 1'020)}, account, rng);  // 2% < 5%
    CHECK(decision.orders.empty());
    CHECK(decision.cancels.empty());
}

TEST_CASE("fundamentalist keeps one live quote and re-quotes only when fair drifts", "[sim][policy]") {
    FundamentalistParams params;
    params.conviction = 0.05;
    params.requote_tolerance = 0.02;
    FundamentalistPolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.open_orders.push_back(OpenOrder{11, "UND", exchange::Side::Buy, 1'100, 5, 0});

    // Fair still ~its resting price: keep the quote, add nothing.
    auto hold = policy.decide(tick(1), {obs("UND", 1'000, 1'105)}, account, rng);
    CHECK(hold.cancels.empty());
    CHECK(hold.orders.empty());

    // Fair moved well away from the resting price: cancel and re-quote.
    auto requote = policy.decide(tick(2), {obs("UND", 1'000, 1'200)}, account, rng);
    REQUIRE(requote.cancels == std::vector<exchange::OrderId>{11});
    REQUIRE(requote.orders.size() == 1);
    CHECK(requote.orders[0].limit_price == 1'200);
}

TEST_CASE("fundamentalist respects its cash budget", "[sim][policy]") {
    FundamentalistPolicy policy(FundamentalistParams{});
    auto rng = rng_for_test();

    AccountView account = rich_account(/*cash=*/500);  // can't afford one share at 1'100
    auto broke = policy.decide(tick(), {obs("UND", 1'000, 1'100)}, account, rng);
    CHECK(broke.orders.empty());

    // Committed cash counts against the budget too.
    AccountView committed = rich_account(/*cash=*/2'000);
    committed.buy_exposure = 1'500;
    auto squeezed = policy.decide(tick(), {obs("UND", 1'000, 1'100)}, committed, rng);
    CHECK(squeezed.orders.empty());
}

TEST_CASE("momentum chases the tape both ways and respects its position cap", "[sim][policy]") {
    MomentumParams params;
    params.enter_return = 0.03;
    params.order_qty = 10;
    params.max_position = 20;
    params.chase = 0.01;
    MomentumPolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.positions["DWN"] = 15;

    auto decision =
        policy.decide(tick(), {obs("UP", 1'000, 0, +0.05), obs("DWN", 1'000, 0, -0.05)}, account, rng);
    REQUIRE(decision.orders.size() == 2);
    CHECK(decision.orders[0].symbol == "UP");
    CHECK(decision.orders[0].side == exchange::Side::Buy);
    CHECK(decision.orders[0].limit_price == 1'010);  // pays through the last print
    CHECK(decision.orders[1].symbol == "DWN");
    CHECK(decision.orders[1].side == exchange::Side::Sell);
    CHECK(decision.orders[1].limit_price == 990);  // hits bids below the last print
    CHECK(decision.orders[1].qty == 10);

    // At the cap it stops chasing.
    account.positions["UP"] = 20;
    auto capped = policy.decide(tick(), {obs("UP", 1'000, 0, +0.05)}, account, rng);
    CHECK(capped.orders.empty());

    // A flat tape is no signal.
    auto flat = policy.decide(tick(), {obs("UP", 1'000, 0, 0.0)}, rich_account(), rng);
    CHECK(flat.orders.empty());
}

TEST_CASE("momentum cancels quotes older than its ttl", "[sim][policy]") {
    MomentumParams params;
    params.order_ttl_ticks = 2;
    MomentumPolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.open_orders.push_back(OpenOrder{5, "UP", exchange::Side::Buy, 1'000, 3, /*placed_tick=*/0});
    account.open_orders.push_back(OpenOrder{9, "UP", exchange::Side::Buy, 1'000, 3, /*placed_tick=*/3});

    auto decision = policy.decide(tick(4), {obs("UP", 1'000, 0, 0.0)}, account, rng);
    CHECK(decision.cancels == std::vector<exchange::OrderId>{5});
}

TEST_CASE("contrarian fades the move the momentum trader chases", "[sim][policy]") {
    ContrarianParams params;
    params.fade_return = 0.04;
    params.order_qty = 8;
    ContrarianPolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.positions["UP"] = 30;

    auto decision =
        policy.decide(tick(), {obs("UP", 1'000, 0, +0.06), obs("DWN", 1'000, 0, -0.06)}, account, rng);
    REQUIRE(decision.orders.size() == 2);
    CHECK(decision.orders[0].symbol == "UP");
    CHECK(decision.orders[0].side == exchange::Side::Sell);  // sells the rally momentum buys
    CHECK(decision.orders[1].symbol == "DWN");
    CHECK(decision.orders[1].side == exchange::Side::Buy);  // catches the drop momentum dumps
    CHECK(decision.orders[1].limit_price == 1'000);

    // Small moves are noise to a contrarian.
    auto calm = policy.decide(tick(), {obs("UP", 1'000, 0, +0.02)}, account, rng);
    CHECK(calm.orders.empty());
}

TEST_CASE("noise trader emits small orders near the last print, sells only what it holds",
          "[sim][policy]") {
    NoiseParams params;
    params.trade_probability = 1.0;  // always act, so the test is about the shape
    params.max_order_qty = 3;
    params.max_offset = 0.01;
    NoisePolicy policy(params);
    auto rng = rng_for_test();

    // Holding nothing: every action is a small buy near the last print.
    for (int i = 0; i < 20; ++i) {
        auto decision = policy.decide(tick(i), {obs("ONE", 1'000, 0)}, rich_account(), rng);
        REQUIRE(decision.orders.size() == 1);
        const auto& order = decision.orders[0];
        CHECK(order.side == exchange::Side::Buy);
        CHECK(order.qty >= 1);
        CHECK(order.qty <= 3);
        CHECK(order.limit_price >= 990);
        CHECK(order.limit_price <= 1'010);
    }

    // Holding shares, both sides appear over repeated draws.
    AccountView holder = rich_account();
    holder.positions["ONE"] = 100;
    bool saw_buy = false;
    bool saw_sell = false;
    for (int i = 0; i < 40; ++i) {
        auto decision = policy.decide(tick(i), {obs("ONE", 1'000, 0)}, holder, rng);
        REQUIRE(decision.orders.size() == 1);
        (decision.orders[0].side == exchange::Side::Buy ? saw_buy : saw_sell) = true;
    }
    CHECK(saw_buy);
    CHECK(saw_sell);
}

TEST_CASE("noise trader decisions are reproducible from the same rng stream", "[sim][policy]") {
    NoiseParams params;
    params.trade_probability = 0.4;
    auto run = [&] {
        NoisePolicy policy(params);
        auto rng = rng_for_test(99);
        std::vector<std::string> log;
        for (int i = 0; i < 30; ++i) {
            auto decision = policy.decide(tick(i), {obs("ONE", 1'000, 0), obs("TWO", 500, 0)},
                                          rich_account(), rng);
            for (const auto& order : decision.orders) {
                log.push_back(order.symbol + (order.side == exchange::Side::Buy ? "+B" : "+S") +
                              std::to_string(order.limit_price) + "x" + std::to_string(order.qty));
            }
        }
        return log;
    };
    CHECK(run() == run());
}

TEST_CASE("biased fan never sells the clubs it loves, sells others freely", "[sim][policy]") {
    FundamentalistParams params;
    params.conviction = 0.05;
    BiasedFanPolicy policy(params, /*fan_clubs=*/{"FAN"});
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.positions["FAN"] = 100;
    account.positions["OTH"] = 100;

    // Both trade far above this bot's fair value: a fundamentalist would dump
    // both; the fan dumps only the club it doesn't love.
    auto decision = policy.decide(tick(), {obs("FAN", 1'200, 900), obs("OTH", 1'200, 900)}, account, rng);
    REQUIRE(decision.orders.size() == 1);
    CHECK(decision.orders[0].symbol == "OTH");
    CHECK(decision.orders[0].side == exchange::Side::Sell);
    CHECK(policy.archetype() == "biased_fan");
}

TEST_CASE("fundamentalist opens a real short beyond its holdings when margin headroom permits",
          "[sim][policy]") {
    FundamentalistParams params;
    params.conviction = 0.05;
    params.max_order_qty = 20;
    FundamentalistPolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.max_additional_short["OVR"] = 5;  // holds 0, may go 5 further short

    auto decision = policy.decide(tick(), {obs("OVR", 1'000, 900)}, account, rng);  // 10% over fair
    REQUIRE(decision.orders.size() == 1);
    CHECK(decision.orders[0].side == exchange::Side::Sell);
    CHECK(decision.orders[0].qty <= 5);  // clamped to the margin headroom, not the whole wanted size

    // With no headroom at all (the default), it can't act.
    AccountView no_headroom = rich_account();
    auto abstains = policy.decide(tick(), {obs("OVR", 1'000, 900)}, no_headroom, rng);
    CHECK(abstains.orders.empty());
}

TEST_CASE("fundamentalist refuses to cover a short in a club its skeptic-clubs rule blocks",
          "[sim][policy]") {
    FundamentalistParams params;
    params.conviction = 0.05;
    SkepticPolicy policy(params, /*skeptic_clubs=*/{"SKP"});
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.positions["SKP"] = -50;  // already short its skeptic club
    account.positions["OTH"] = -50;  // short a club it isn't skeptical of

    // Both trade far under this bot's fair value: a fundamentalist would cover
    // (buy back) both; the skeptic covers only the club it isn't skeptical of.
    auto decision = policy.decide(tick(), {obs("SKP", 800, 1'100), obs("OTH", 800, 1'100)}, account, rng);
    REQUIRE(decision.orders.size() == 1);
    CHECK(decision.orders[0].symbol == "OTH");
    CHECK(decision.orders[0].side == exchange::Side::Buy);
    CHECK(policy.archetype() == "skeptic");
}

TEST_CASE("contrarian sells into a rally beyond its holdings when margin headroom permits",
          "[sim][policy]") {
    ContrarianParams params;
    params.fade_return = 0.04;
    params.order_qty = 8;
    ContrarianPolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();
    account.max_additional_short["UP"] = 3;  // holds 0, may go 3 further short

    auto decision = policy.decide(tick(), {obs("UP", 1'000, 0, +0.06)}, account, rng);  // big rally
    REQUIRE(decision.orders.size() == 1);
    CHECK(decision.orders[0].side == exchange::Side::Sell);
    CHECK(decision.orders[0].qty <= 3);  // clamped to headroom, not the full order_qty of 8
}

TEST_CASE("fixture-aware bettor positions on a strong believed edge, then reverts", "[sim][policy]") {
    FixtureAwareParams params;
    params.window_s = 3 * 24 * 3600;
    params.edge_threshold_elo = 90.0;
    params.order_qty = 12;
    FixtureAwarePolicy policy(params);
    auto rng = rng_for_test();

    AccountView account = rich_account();

    // Far from kickoff: nothing to do.
    MarketObservation far = obs("HOM", 1'000, 0);
    far.upcoming_edge = 150.0;
    far.seconds_to_kickoff = 10 * 24 * 3600;
    CHECK(policy.decide(tick(1), {far}, account, rng).orders.empty());

    // Entering the window with a strong believed edge: buy the matchup.
    MarketObservation near = far;
    near.seconds_to_kickoff = 2 * 24 * 3600;
    auto enter = policy.decide(tick(2), {near}, account, rng);
    REQUIRE(enter.orders.size() == 1);
    CHECK(enter.orders[0].side == exchange::Side::Buy);
    CHECK(enter.orders[0].qty == 12);

    // Still in the window: no re-entry, no doubling up.
    near.seconds_to_kickoff = 1 * 24 * 3600;
    CHECK(policy.decide(tick(3), {near}, account, rng).orders.empty());

    // Match played (the bet filled meanwhile); next fixture far away: unwind
    // back to the pre-match baseline of zero.
    account.positions["HOM"] = 12;
    MarketObservation after = obs("HOM", 1'000, 0);
    after.upcoming_edge = 0.0;
    after.seconds_to_kickoff = 7 * 24 * 3600;
    auto revert = policy.decide(tick(4), {after}, account, rng);
    REQUIRE(revert.orders.size() == 1);
    CHECK(revert.orders[0].side == exchange::Side::Sell);
    CHECK(revert.orders[0].qty == 12);

    // A weak edge inside the window is not a bet.
    FixtureAwarePolicy timid(params);
    MarketObservation weak_edge = near;
    weak_edge.upcoming_edge = 30.0;
    CHECK(timid.decide(tick(5), {weak_edge}, account, rng).orders.empty());
}

TEST_CASE("fleet builder cycles archetypes and randomizes per-bot parameters", "[sim][fleet]") {
    const std::vector<ClubConfig> clubs = {
        ClubConfig{"AAA", "Alpha", 80, 5'000},
        ClubConfig{"BBB", "Beta", 52, 5'000},
        ClubConfig{"CCC", "Gamma", 30, 5'000},
        ClubConfig{"DDD", "Delta", 20, 5'000},
    };
    SeedTree seeds(42);

    auto fleet = make_bot_fleet(9, clubs, seeds);
    REQUIRE(fleet.size() == 9);

    // The first seven cover every archetype once; the cycle then repeats.
    std::set<std::string> archetypes;
    for (std::size_t i = 0; i < 7; ++i) archetypes.insert(fleet[i].archetype);
    CHECK(archetypes.size() == 7);
    CHECK(fleet[7].archetype == fleet[0].archetype);

    // Names are unique; specs carry the bot's own seed stream and a policy.
    std::set<std::string> names;
    for (const auto& spec : fleet) {
        CHECK(names.insert(spec.name).second);
        CHECK(spec.policy != nullptr);
        CHECK(spec.policy->archetype() == spec.archetype);
    }
    CHECK(fleet[0].seed != fleet[7].seed);  // same archetype, different private stream

    // Same master seed rebuilds the identical fleet (parameters included).
    auto fleet_again = make_bot_fleet(9, clubs, seeds);
    for (std::size_t i = 0; i < fleet.size(); ++i) {
        CHECK(fleet[i].name == fleet_again[i].name);
        CHECK(fleet[i].seed == fleet_again[i].seed);
        CHECK(fleet[i].belief.initial_noise_sigma == fleet_again[i].belief.initial_noise_sigma);
        CHECK(fleet[i].valuation.optimism == fleet_again[i].valuation.optimism);
    }

    // A biased fan exists (positive bias) and a skeptic exists (negative
    // bias, the mirror archetype) -- every other archetype carries no bias.
    bool found_fan = false;
    bool found_skeptic = false;
    for (const auto& spec : fleet) {
        if (spec.archetype == "biased_fan") {
            found_fan = true;
            CHECK(!spec.belief.bias.empty());
            for (const auto& [club, bias] : spec.belief.bias) CHECK(bias >= 100.0);
        } else if (spec.archetype == "skeptic") {
            found_skeptic = true;
            CHECK(!spec.belief.bias.empty());
            for (const auto& [club, bias] : spec.belief.bias) CHECK(bias <= -100.0);
        } else {
            CHECK(spec.belief.bias.empty());
        }
    }
    CHECK(found_fan);
    CHECK(found_skeptic);
}

TEST_CASE("fleet builder can produce a single-archetype fleet", "[sim][fleet]") {
    const std::vector<ClubConfig> clubs = {ClubConfig{"AAA", "Alpha", 80, 5'000},
                                           ClubConfig{"BBB", "Beta", 52, 5'000}};
    auto fleet = make_bot_fleet(4, clubs, SeedTree(7), std::string("fundamentalist"));
    REQUIRE(fleet.size() == 4);
    for (const auto& spec : fleet) {
        CHECK(spec.archetype == "fundamentalist");
        CHECK(spec.policy->archetype() == "fundamentalist");
    }
    CHECK(fleet[0].name == "fundamentalist_1");
    CHECK(fleet[3].name == "fundamentalist_4");
}
