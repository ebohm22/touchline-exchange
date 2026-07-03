// Capstone (plan 2.7/§6): an engineered short squeeze. A heavily
// favored club, fragile margin settings, and a full season of real Elo-driven
// results reliably produce cascading margin calls and forced buy-ins as bots
// caught short a winning club get squeezed -- and the whole cascade must stay
// stable and ledger-consistent throughout, not just at the end. Kept separate
// from the general season capstone (test_season_simulator.cpp) so this
// specific, deliberately engineered scenario is independently discoverable/
// runnable and doesn't pollute the general config.

#include <map>
#include <optional>
#include <set>

#include <catch2/catch_test_macros.hpp>

#include "exchange/observer/season_event.hpp"
#include "exchange/observer/season_recording.hpp"
#include "exchange/sim/season_simulator.hpp"

using namespace exchange;
using namespace exchange::custody;
using namespace exchange::sim;
using namespace exchange::observer;

namespace {

SeasonConfig squeeze_config(std::uint64_t seed) {
    SeasonConfig config;
    config.clubs = {
        // DOM is heavily favored (100 last-season points vs. single digits for
        // everyone else) -- an Elo gap this large wins the large majority of
        // its matches across a full season, driving a sustained price/dividend
        // uptrend that punishes anyone short it.
        ClubConfig{"DOM", "Dominant", 100, 60'000},
        ClubConfig{"BBB", "Beta", 15, 40'000},
        ClubConfig{"CCC", "Gamma", 12, 35'000},
        ClubConfig{"DDD", "Delta", 10, 30'000},
        ClubConfig{"EEE", "Epsilon", 8, 25'000},
        ClubConfig{"FFF", "Zeta", 5, 20'000},
    };
    config.seed = seed;
    config.bot_count = 28;  // four full cycles of the 7-archetype fleet
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 1;
    config.io_threads = 2;
    config.listing.share_divisor = 100;  // thinner house inventory -> more secondary trading

    MarginConfig margin;
    margin.initial_buffer = 0.2;  // cheap to open a short
    // A deliberately aggressive ratio for this engineered scenario: bots start
    // with $10k of capital but take shorts sized in the tens of shares (a few
    // hundred dollars of liability at these price levels), so a
    // realistic-scale maintenance ratio (0.3-0.9) never binds -- the short is
    // just too small a fraction of the account's total equity to breach.
    // This value is intentionally illustrative, not a realistic brokerage
    // number, chosen so the squeeze mechanism is reliably exercised by the
    // test rather than left to chance at production scale (verified stable
    // and margin-triggering across several seeds empirically before picking
    // this one).
    margin.maintenance_ratio = 7.0;
    margin.short_interest_cap_fraction = 0.6;
    margin.grace_window_s = 0;  // immediate liquidation, no self-cure window
    margin.liquidation_bound_ticks = 500;
    margin.liquidation_chunk_fraction = 1.0;  // close the whole breach in one incremental step
    config.margin = margin;
    return config;
}

}  // namespace

TEST_CASE("01 an engineered squeeze produces margin calls and forced liquidations, "
          "stable and ledger-consistent throughout",
          "[sim][capstone][squeeze]") {
    SeasonRecording recording;
    SeasonConfig config = squeeze_config(42);
    config.recording = &recording;

    SeasonSimulator sim(std::move(config));
    const SeasonReport report = sim.run();

    // The system remained stable and ledger-consistent throughout -- not just
    // at the end (the run() call itself would have thrown on any protocol
    // violation, fill mismatch, or dividend-oracle mismatch; this is the
    // standing invariant check, extended with the margin
    // consistency companion check, on top).
    REQUIRE(report.ledger_integrity_ok);

    const std::vector<SeasonEvent> events = recording.events_from(1, recording.size());

    int margin_calls = 0;
    int forced_liquidations = 0;
    std::set<AccountId> squeezed_accounts;
    for (const SeasonEvent& event : events) {
        if (event.type == SeasonEventType::MarginCall) {
            ++margin_calls;
            squeezed_accounts.insert(*event.account_id);
        } else if (event.type == SeasonEventType::ForcedLiquidation) {
            ++forced_liquidations;
        }
    }

    // The engineered bias produced real squeezes: margin calls followed by
    // forced buy-ins closing them.
    REQUIRE(margin_calls > 0);
    REQUIRE(forced_liquidations > 0);

    // Every ForcedLiquidation event is for an account a MarginCall actually
    // flagged first -- the cascade is a real causal sequence, not noise.
    for (const SeasonEvent& event : events) {
        if (event.type != SeasonEventType::ForcedLiquidation) continue;
        REQUIRE(squeezed_accounts.count(*event.account_id) == 1);
    }

    // Any Insolvency event (not required, but if it occurred) landed an
    // account that had genuinely been through a margin call first -- the
    // defined terminal state (2.4), never an undefined one.
    for (const SeasonEvent& event : events) {
        if (event.type != SeasonEventType::Insolvency) continue;
        REQUIRE(squeezed_accounts.count(*event.account_id) == 1);
    }

    // DOM's price genuinely trended up over the season (the mechanism driving
    // the squeeze) -- first vs. last recorded trade price on DOM.
    std::optional<Price> first_dom_price;
    std::optional<Price> last_dom_price;
    for (const SeasonEvent& event : events) {
        if (event.type != SeasonEventType::Trade || event.symbol != "DOM") continue;
        if (!first_dom_price.has_value()) first_dom_price = event.trade_price;
        last_dom_price = event.trade_price;
    }
    REQUIRE(first_dom_price.has_value());
    REQUIRE(last_dom_price.has_value());
    REQUIRE(*last_dom_price > *first_dom_price);
}

TEST_CASE("02 the engineered squeeze reproduces byte for byte from its seed",
          "[sim][capstone][squeeze]") {
    auto run_once = [] {
        SeasonSimulator sim(squeeze_config(42));
        return sim.run().canonical();
    };
    REQUIRE(run_once() == run_once());
}
