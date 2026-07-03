// Capstone: a full market maker runs
// a seeded synthetic season through the REAL exchange + brokerage stack, and the headline
// A/B compares the same seed with and without it. Like the season-simulator capstone,
// the run is a CONTINUOUS differential test: every MM fill is validated against
// the shadow book, every MM dividend against the independent oracle, and the
// MM engine cross-checks its own FIFO position and derived cash against the
// ledger echo every turn -- a season that completes at all has already passed
// thousands of those checks. The cases below add the market maker's behavioral bar.

#include <cstdint>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/sim/market_maker.hpp"
#include "exchange/sim/season_simulator.hpp"

using namespace exchange::custody;
using namespace exchange::sim;

namespace {

// Six clubs, six gameweeks, eight bots -- enough market for real dynamics,
// small enough for sanitizer builds even with the MM's heavy quote traffic.
SeasonConfig base_config(std::uint64_t seed) {
    SeasonConfig config;
    config.clubs = {
        ClubConfig{"AAA", "Alpha", 84, 50'000},   ClubConfig{"BBB", "Beta", 70, 40'000},
        ClubConfig{"CCC", "Gamma", 58, 35'000},   ClubConfig{"DDD", "Delta", 48, 30'000},
        ClubConfig{"EEE", "Epsilon", 36, 25'000}, ClubConfig{"FFF", "Zeta", 22, 20'000},
    };
    config.seed = seed;
    config.bot_count = 8;
    config.max_gameweeks = 6;
    config.pre_match_trading_days = 2;
    config.tape_lookback_rounds = 3;
    config.relegation_count = 2;
    config.io_threads = 2;
    config.listing.share_divisor = 200;  // secondary-market season (see the season-simulator capstone)
    return config;
}

MarketMakerConfig mm_config() {
    MarketMakerConfig mm;  // defaults are the committed config/market_maker.json values
    mm.pre_match_window_s = 30 * 3600;  // the test season's day rounds are 24/48h out
    return mm;
}

SeasonReport run_season(const SeasonConfig& config) { return SeasonSimulator(config).run(); }

// A one-sided or empty book is effectively untradeable, so an average spread
// taken only over the two-sided moments is a biased sample (without the MM,
// books are two-sided only in rare coincidentally-tight moments). The honest
// cost-to-cross metric charges a fixed large penalty for every untradeable
// observation, so "the market is usually one-sided" shows up as an expensive
// effective spread. Prices here are ~600-1400 ticks, so 500 ticks is a clear
// "no market" cost, applied identically to both arms of the A/B.
constexpr std::int64_t kNoLiquidityPenalty = 500;

struct Liquidity {
    double effective_spread = 0.0;  // mean cost-to-cross, untradeable = penalty
    double two_sided_frac = 0.0;    // fraction of (round, symbol) observations that were two-sided
};

Liquidity liquidity(const SeasonReport& report) {
    std::size_t two = 0, one = 0;
    std::int64_t spread = 0;
    for (const auto& gw : report.per_gameweek) {
        two += gw.two_sided_books;
        one += gw.one_sided_books;
        spread += gw.spread_ticks_sum;
    }
    Liquidity out;
    const std::size_t total = two + one;
    if (total > 0) {
        out.effective_spread =
            static_cast<double>(spread + kNoLiquidityPenalty * static_cast<std::int64_t>(one)) /
            static_cast<double>(total);
        out.two_sided_frac = static_cast<double>(two) / static_cast<double>(total);
    }
    return out;
}

}  // namespace

TEST_CASE("MM01 a market-maker season reproduces byte for byte from its seed", "[mm][season][capstone]") {
    SeasonConfig config = base_config(/*seed=*/42);
    config.market_maker = mm_config();

    const SeasonReport first = run_season(config);
    const SeasonReport second = run_season(config);
    // The MM is a lock-step participant like every bot, so determinism
    // is untouched: same seed -> identical trades, prices, dividends, AND the
    // full MM P&L decomposition.
    REQUIRE(first.canonical() == second.canonical());
    REQUIRE(first.market_maker.has_value());
    CHECK(first.market_maker->canonical() == second.market_maker->canonical());

    SeasonConfig other = config;
    other.seed = 43;
    CHECK(run_season(other).canonical() != first.canonical());
}

TEST_CASE("MM02 the market maker tightens spreads and keeps books two-sided", "[mm][season][capstone]") {
    // The headline A/B (success criterion 2): the SAME seed, with and without
    // the MM. Its continuous two-sided quoting must measurably narrow the
    // average spread and raise the fraction of the time a book has both sides.
    const SeasonReport without = run_season(base_config(/*seed=*/42));

    SeasonConfig with_config = base_config(/*seed=*/42);
    with_config.market_maker = mm_config();
    const SeasonReport with = run_season(with_config);

    const Liquidity a = liquidity(without);
    const Liquidity b = liquidity(with);

    INFO("without MM: effective_spread=" << a.effective_spread << " two_sided_frac=" << a.two_sided_frac);
    INFO("with MM:    effective_spread=" << b.effective_spread << " two_sided_frac=" << b.two_sided_frac);

    CHECK(b.two_sided_frac > a.two_sided_frac);  // the MM keeps far more books two-sided
    CHECK(b.effective_spread < a.effective_spread);  // and makes the market far cheaper to cross
    // The MM pulls its quotes in each result-reaction round (every symbol just
    // played), so ~2/3 of rounds are fully quoted -- but that is already a
    // transformation of the sparse baseline.
    CHECK(b.two_sided_frac > 0.6);
    CHECK(a.two_sided_frac < 0.5);  // the un-made market is one-sided most of the time
    // Providing liquidity, not just noise: the market clears at least as much
    // volume with the MM present as without.
    CHECK(with.total_trades >= without.total_trades);
    CHECK(with.market_maker->maker_volume > 0);  // the MM really is a maker
}

TEST_CASE("MM03 the P&L decomposes and reconciles to net worth to the cent", "[mm][season][capstone]") {
    SeasonConfig config = base_config(/*seed=*/7);
    config.market_maker = mm_config();
    const SeasonReport report = run_season(config);
    REQUIRE(report.market_maker.has_value());
    const MarketMakerReport& mm = *report.market_maker;

    // session_pnl is exactly its three named components...
    CHECK(mm.session_pnl == mm.realized_spread + mm.inventory_mtm + mm.dividends);
    // ...and reconciles to net worth minus the $10k it started with -- so "how
    // much money" always decomposes into "where from", with nothing missing.
    CHECK(mm.session_pnl == mm.final_net_worth - config.listing.starting_cash);
    // A functioning MM captured some spread and marked some inventory; it did
    // not vaporize its account.
    CHECK(mm.final_net_worth > 0);
    CHECK(mm.quotes_placed > 0);
    CHECK(report.ledger_integrity_ok);  // issued == house + Σ brokers + MM, all season
}

TEST_CASE("MM08 the market maker's own trades pay the transaction fee without diverging "
          "from the ledger",
          "[mm][season][capstone][economy]") {
    // Regression test: the MM engine keeps its own independent expected_cash()
    // (used for the cash-divergence invariant check every decide() call) purely
    // from fill notional. With the closed economy on, the real ledger ALSO
    // deducts a transaction fee on every one of the MM's fills -- if the
    // engine isn't told about that fee (MarketMakerEngine::on_fee), its
    // tracked cash silently drifts from the real ledger and the season aborts
    // mid-run with "market_maker: cash divergence". A season that completes at
    // all already proves the fix; the assertions below add the P&L identity.
    SeasonConfig config = base_config(/*seed=*/7);
    config.market_maker = mm_config();
    config.economy.transaction_fee_bps = 20;
    config.economy.ipo_proceeds_pool_bps = 3000;
    config.economy.pool_funded_dividends = true;

    const SeasonReport report = run_season(config);  // throws on divergence -- completing is the proof
    REQUIRE(report.market_maker.has_value());
    const MarketMakerReport& mm = *report.market_maker;

    // The fee is folded into realized_spread as a genuine cost,
    // so the decomposition identity still holds exactly with the economy on.
    CHECK(mm.session_pnl == mm.realized_spread + mm.inventory_mtm + mm.dividends);
    CHECK(mm.session_pnl == mm.final_net_worth - config.listing.starting_cash);
    CHECK(mm.quotes_placed > 0);
    CHECK(report.ledger_integrity_ok);
    REQUIRE(report.closed_economy);
    CHECK(report.cash_conserved);  // Σ account cash + pool == initial allocation, MM included
}

TEST_CASE("MM04 the match-window state machine reduces adverse selection vs always-tight quoting",
          "[mm][season][capstone]") {
    // Success criterion 3: run the naive always-tight configuration (windows
    // off) against the tuned one on the SAME seed. The naive MM keeps quoting
    // through the result reaction at a STALE fair value and gets picked off by
    // belief-updated bots; the defended MM pulls and has no exposure. A tight
    // half-spread is used so the result's price impact bites THROUGH the spread
    // (a wide spread would protect even a naive quote from small moves, and the
    // point being measured is the informed-flow pickoff, not the spread).
    MarketMakerConfig sharp = mm_config();
    sharp.base_half_spread = 4;
    sharp.base_size = 12;

    SeasonConfig tuned_config = base_config(/*seed=*/42);
    tuned_config.market_maker = sharp;
    const SeasonReport tuned = run_season(tuned_config);

    SeasonConfig naive_config = base_config(/*seed=*/42);
    naive_config.market_maker = sharp.naive_windows();
    const SeasonReport naive = run_season(naive_config);

    REQUIRE(tuned.market_maker.has_value());
    REQUIRE(naive.market_maker.has_value());
    INFO("tuned adverse=" << tuned.market_maker->adverse_selection
                          << " naive adverse=" << naive.market_maker->adverse_selection);
    // The defended MM never quotes while at an informational disadvantage, so
    // it carries no adverse-selection exposure at all; the naive MM does, and
    // it is a net loss (picked off more than it captures).
    CHECK(tuned.market_maker->adverse_selection == 0);
    CHECK(naive.market_maker->adverse_selection < 0);
    CHECK(naive.market_maker->adverse_selection < tuned.market_maker->adverse_selection);
}

TEST_CASE("MM05 the loss-limit kill switch fires and halts all quoting", "[mm][season][capstone][risk]") {
    // Force the kill switch: a punishingly low
    // loss limit trips the moment inventory marks against the MM. Once fired,
    // the engine cancels everything and never quotes again this season.
    SeasonConfig config = base_config(/*seed=*/42);
    MarketMakerConfig mm = mm_config();
    mm.loss_limit = 1;  // one cent of drawdown halts it
    config.market_maker = mm;
    const SeasonReport report = run_season(config);

    REQUIRE(report.market_maker.has_value());
    CHECK(report.market_maker->kill_switch_fired);
    CHECK(report.market_maker->quotes_cancelled > 0);
    // The season still completes cleanly with a halted MM: the rest of the
    // market carries on, ledger intact.
    CHECK(report.ledger_integrity_ok);
    CHECK(report.gameweeks_played == 6);
}

TEST_CASE("MM06 an oversized inventory triggers a logged taker unwind", "[mm][season][capstone][risk]") {
    // Force the unwind: a max_position below
    // the opening seed leaves the MM immediately over its limit, so once a bid
    // is present it crosses the spread to reduce -- an explicit, counted action.
    SeasonConfig config = base_config(/*seed=*/42);
    MarketMakerConfig mm = mm_config();
    mm.max_position = 20;  // seed_qty is 24 -> starts above the 0.8*20=16 trigger
    mm.loss_limit = 100'000'000;  // keep the kill switch out of the way
    config.market_maker = mm;
    const SeasonReport report = run_season(config);

    REQUIRE(report.market_maker.has_value());
    CHECK(report.market_maker->unwinds > 0);
    CHECK(report.market_maker->taker_volume > 0);
    CHECK(report.ledger_integrity_ok);
}

TEST_CASE("MM07 a normal tuned season never breaches risk limits", "[mm][season][capstone][risk]") {
    // The complement of MM05/MM06: across a full
    // season the tuned MM survives every gameweek's result shock without the
    // kill switch firing, and its books stay healthy.
    SeasonConfig config = base_config(/*seed=*/7);
    config.market_maker = mm_config();
    const SeasonReport report = run_season(config);

    REQUIRE(report.market_maker.has_value());
    CHECK_FALSE(report.market_maker->kill_switch_fired);
    CHECK(report.ledger_integrity_ok);
    // The MM shaped a live, mostly two-sided market all season.
    CHECK(liquidity(report).two_sided_frac > 0.6);
}
