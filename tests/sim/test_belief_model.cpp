// BeliefModel: each bot's private, noisy view of club strength (plan 2.2).
//
// THE BELIEF-ISOLATION REGRESSION TEST (plan 2.5 / 3.3). The one rule that
// makes the whole simulation meaningful: a belief model may see PUBLIC data
// (last season's points, final results) plus its own private noise -- never
// SyntheticWorldSimulator's true evolving ratings. Enforcement is by
// construction, checked here two ways:
//
//  1. At the type level: this file never includes synthetic_world.hpp, and
//     everything a BeliefModel consumes below is built by hand from public
//     value types (ClubConfig, Fixture, MatchResult). BeliefModel has no
//     constructor or method that accepts a SeasonProvider, let alone the
//     simulator -- there is no code path to the true ratings. The simulator
//     side of the boundary holds up its half by keeping the rating state
//     private with NO accessor (see synthetic_world.hpp).
//
//  2. Behaviorally: bots with different private seeds genuinely DISAGREE
//     while looking at identical public data -- the designed-in disagreement
//     of plan 1.1. If beliefs ever collapsed into one shared truth, these
//     checks go red before the market silently goes quiet.

#include <cmath>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/config.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/sim/belief_model.hpp"
#include "exchange/sim/elo.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

const std::vector<ClubConfig> kClubs = {
    ClubConfig{"AAA", "Alpha", 80, 5'000},
    ClubConfig{"BBB", "Beta", 52, 5'000},
    ClubConfig{"CCC", "Gamma", 30, 5'000},
};

BeliefParams noiseless() {
    BeliefParams p;
    p.initial_noise_sigma = 0.0;
    p.update_noise_sigma = 0.0;
    return p;
}

}  // namespace

TEST_CASE("beliefs seed from the public points mapping plus private noise only", "[sim][belief]") {
    // Zero noise reproduces the public methodology exactly...
    BeliefModel clean(kClubs, noiseless(), 1);
    CHECK(clean.estimated_strength("AAA") == strength_from_points(80));
    CHECK(clean.estimated_strength("CCC") == strength_from_points(30));

    // ...and the private perturbation is all that separates a noisy bot from it.
    BeliefParams noisy;
    noisy.initial_noise_sigma = 60.0;
    BeliefModel bot(kClubs, noisy, 1);
    CHECK(bot.estimated_strength("AAA") != strength_from_points(80));
}

TEST_CASE("bots with different private seeds disagree on identical public data", "[sim][belief]") {
    BeliefParams params;  // default private noise
    BeliefModel bot_a(kClubs, params, 101);
    BeliefModel bot_b(kClubs, params, 202);

    // Same public inputs, different private streams: genuine disagreement.
    CHECK(bot_a.estimated_strength("AAA") != bot_b.estimated_strength("AAA"));
    CHECK(bot_a.estimated_strength("BBB") != bot_b.estimated_strength("BBB"));

    // And the same private seed reproduces the same beliefs (determinism).
    BeliefModel bot_a_again(kClubs, params, 101);
    CHECK(bot_a.estimated_strength("AAA") == bot_a_again.estimated_strength("AAA"));
}

TEST_CASE("a public result moves the winner up and the loser down", "[sim][belief]") {
    BeliefModel bot(kClubs, noiseless(), 7);
    const double aaa_before = bot.estimated_strength("AAA");
    const double ccc_before = bot.estimated_strength("CCC");

    // CCC (weak) beats AAA (strong) away from home: a shock result.
    Fixture fixture{1, 1, "AAA", "CCC", 1'000};
    bot.update_from_result(fixture, MatchResult{1, 0, 2, true});

    CHECK(bot.estimated_strength("AAA") < aaa_before);
    CHECK(bot.estimated_strength("CCC") > ccc_before);

    // The shock update is big: the bot expected AAA to win comfortably, so
    // most of K moves (default K = 24, expectation ~0.89 -> ~21 Elo).
    CHECK(aaa_before - bot.estimated_strength("AAA") > 15.0);
}

TEST_CASE("an expected win barely moves beliefs; non-final results not at all", "[sim][belief]") {
    BeliefModel bot(kClubs, noiseless(), 7);
    const double aaa_before = bot.estimated_strength("AAA");

    // Strong home side beats weak visitor: near-fully expected.
    Fixture fixture{1, 1, "AAA", "CCC", 1'000};
    bot.update_from_result(fixture, MatchResult{1, 2, 0, true});
    const double expected_gain = bot.estimated_strength("AAA") - aaa_before;
    CHECK(expected_gain > 0.0);
    CHECK(expected_gain < 10.0);  // a fraction of K: it was priced in

    // A non-final row is not information.
    const double frozen = bot.estimated_strength("AAA");
    bot.update_from_result(fixture, MatchResult{1, 0, 9, false});
    CHECK(bot.estimated_strength("AAA") == frozen);
}

TEST_CASE("per-bot reaction weight (K) shapes how hard the same news lands", "[sim][belief]") {
    BeliefParams slow = noiseless();
    slow.update_k = 8.0;
    BeliefParams fast = noiseless();
    fast.update_k = 32.0;

    BeliefModel slow_bot(kClubs, slow, 5);
    BeliefModel fast_bot(kClubs, fast, 5);
    const double before = slow_bot.estimated_strength("CCC");

    Fixture fixture{1, 1, "AAA", "CCC", 1'000};
    const MatchResult upset{1, 0, 1, true};
    slow_bot.update_from_result(fixture, upset);
    fast_bot.update_from_result(fixture, upset);

    const double slow_move = slow_bot.estimated_strength("CCC") - before;
    const double fast_move = fast_bot.estimated_strength("CCC") - before;
    CHECK(slow_move > 0.0);
    CHECK(fast_move > slow_move);  // same public fact, different private weighting
}

TEST_CASE("a fan's bias is permanent and evidence-immune", "[sim][belief]") {
    BeliefParams fan = noiseless();
    fan.bias["CCC"] = 150.0;
    BeliefModel fan_bot(kClubs, fan, 9);
    BeliefModel neutral_bot(kClubs, noiseless(), 9);

    CHECK(fan_bot.estimated_strength("CCC") == neutral_bot.estimated_strength("CCC") + 150.0);

    // CCC keep losing; the fan keeps believing (the bias survives updates
    // because evidence adjusts the working estimate, not the loyalty).
    for (std::uint64_t i = 1; i <= 5; ++i) {
        Fixture fixture{i, static_cast<std::uint32_t>(i), "CCC", "BBB", 1'000};
        const MatchResult loss{i, 0, 3, true};
        fan_bot.update_from_result(fixture, loss);
        neutral_bot.update_from_result(fixture, loss);
    }
    CHECK(fan_bot.estimated_strength("CCC") == neutral_bot.estimated_strength("CCC") + 150.0);
    CHECK(fan_bot.estimated_strength("CCC") > neutral_bot.estimated_strength("CCC"));
}

TEST_CASE("unknown symbols read as league average", "[sim][belief]") {
    BeliefModel bot(kClubs, noiseless(), 3);
    CHECK(bot.estimated_strength("ZZZ") == kBaseElo);
}
