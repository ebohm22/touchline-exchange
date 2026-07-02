// ValuationModel: belief -> fair price (plan 2.2). Anchored on the PUBLIC
// listing points->price mapping (zero belief noise + zero dividend horizon
// reproduces the opening price exactly), plus a deliberately myopic expected-
// dividend component and per-bot optimism/anchoring tilts.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/config.hpp"
#include "exchange/custody/listing_book.hpp"
#include "exchange/sim/belief_model.hpp"
#include "exchange/sim/elo.hpp"
#include "exchange/sim/valuation_model.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

const std::vector<ClubConfig> kClubs = {
    ClubConfig{"AAA", "Alpha", 80, 5'000},
    ClubConfig{"CCC", "Gamma", 30, 5'000},
};

BeliefModel clean_beliefs() {
    BeliefParams p;
    p.initial_noise_sigma = 0.0;
    p.update_noise_sigma = 0.0;
    return BeliefModel(kClubs, p, 1);
}

}  // namespace

TEST_CASE("zero noise and zero horizon reproduce the listing's opening price", "[sim][valuation]") {
    ListingParams listing;
    DividendFormula formula;
    ValuationParams params;
    params.dividend_horizon_gameweeks = 0;

    ValuationModel model(listing, formula, params);
    BeliefModel beliefs = clean_beliefs();

    for (const auto& club : kClubs) {
        CHECK(model.fair_value(club.symbol, beliefs, 38, /*market=*/0) == opening_price(club, listing));
    }
}

TEST_CASE("a stronger belief is worth a higher fair value", "[sim][valuation]") {
    ValuationModel model(ListingParams{}, DividendFormula{}, ValuationParams{});
    BeliefModel beliefs = clean_beliefs();
    CHECK(model.fair_value("AAA", beliefs, 38, 0) > model.fair_value("CCC", beliefs, 38, 0));
}

TEST_CASE("the dividend horizon adds value and shrinks as the season runs out", "[sim][valuation]") {
    ListingParams listing;
    DividendFormula formula;
    ValuationParams myopic;
    myopic.dividend_horizon_gameweeks = 0;
    ValuationParams horizon;
    horizon.dividend_horizon_gameweeks = 4;

    ValuationModel myopic_model(listing, formula, myopic);
    ValuationModel horizon_model(listing, formula, horizon);
    BeliefModel beliefs = clean_beliefs();

    // Dividends floored at zero can only add value.
    CHECK(horizon_model.fair_value("AAA", beliefs, 38, 0) > myopic_model.fair_value("AAA", beliefs, 38, 0));

    // With one gameweek left, only one payout remains in the estimate.
    CHECK(horizon_model.fair_value("AAA", beliefs, 1, 0) < horizon_model.fair_value("AAA", beliefs, 38, 0));
    CHECK(horizon_model.fair_value("AAA", beliefs, 0, 0) == myopic_model.fair_value("AAA", beliefs, 0, 0));
}

TEST_CASE("stronger clubs expect bigger per-gameweek dividends", "[sim][valuation]") {
    ValuationModel model(ListingParams{}, DividendFormula{}, ValuationParams{});
    const double strong = model.expected_dividend_per_gameweek(strength_from_points(80));
    const double weak = model.expected_dividend_per_gameweek(strength_from_points(30));
    CHECK(strong > weak);
    CHECK(weak >= 0.0);
    // Order of magnitude sanity: a title contender's expected weekly payout is
    // tens of cents per share under the default formula, not zero, not dollars.
    CHECK(strong > 20.0);
    CHECK(strong < 100.0);
}

TEST_CASE("market anchoring blends toward the traded price", "[sim][valuation]") {
    ListingParams listing;
    DividendFormula formula;
    ValuationParams pure;
    pure.market_anchor = 0.0;
    ValuationParams anchored;
    anchored.market_anchor = 0.5;

    BeliefModel beliefs = clean_beliefs();
    ValuationModel pure_model(listing, formula, pure);
    ValuationModel anchored_model(listing, formula, anchored);

    const exchange::Price model_fair = pure_model.fair_value("AAA", beliefs, 38, 0);
    const exchange::Price market = model_fair + 400;
    const exchange::Price blended = anchored_model.fair_value("AAA", beliefs, 38, market);
    CHECK(blended > model_fair);
    CHECK(blended < market);
}

TEST_CASE("optimism tilts fair value multiplicatively; the floor is one cent", "[sim][valuation]") {
    ListingParams listing;
    DividendFormula formula;
    ValuationParams bullish;
    bullish.optimism = 1.05;
    ValuationParams bearish;
    bearish.optimism = 0.95;

    BeliefModel beliefs = clean_beliefs();
    CHECK(ValuationModel(listing, formula, bullish).fair_value("AAA", beliefs, 38, 0) >
          ValuationModel(listing, formula, bearish).fair_value("AAA", beliefs, 38, 0));

    // Even a worthless club never values below one tick.
    ListingParams tiny;
    tiny.base_opening_price = 0;
    tiny.point_price_step = 0;
    ValuationParams zero_horizon;
    zero_horizon.dividend_horizon_gameweeks = 0;
    CHECK(ValuationModel(tiny, formula, zero_horizon).fair_value("CCC", beliefs, 38, 0) == 1);
}
