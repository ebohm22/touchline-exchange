// Market-maker unit tests (plan 2.7). The strategy math and the
// order-management state machine are pure functions / small state machines, so
// every one of the plan's test items is an exact-value assertion here -- no
// networking, no server, no season. The full-season A/B behavioral test lives
// in server_tests (test_market_maker_season.cpp); this file pins the pieces.

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/sim/market_maker.hpp"

using namespace exchange::custody;
using namespace exchange::sim;
using exchange::OrderId;
using exchange::Price;
using exchange::Qty;
using exchange::Side;

namespace {

MarketMakerConfig base_config() {
    MarketMakerConfig c;
    c.base_half_spread = 10;
    c.base_size = 6;
    c.skew_ticks_per_share = 0.5;
    c.max_position = 60;
    c.requote_tolerance_ticks = 2;
    c.refresh_remaining_fraction = 0.5;
    c.unwind_trigger_fraction = 0.8;   // trigger at 48
    c.unwind_release_fraction = 0.6;   // release to 36
    c.max_gross_exposure = 100'000'000;  // effectively unbounded for most tests
    c.loss_limit = 150'000;
    return c;
}

// A generously-funded, generously-inventoried, generously-headroomed
// desired_quotes so cash/gross/no-short caps never bind unless a test intends
// them to. sellable is held ample (not tied to pos) so a two-sided quote is
// produced even from a flat book -- the pure policy under test, with the
// no-short interaction covered separately.
DesiredQuotes quotes_at(const MarketMakerConfig& c, Price fair, Shares pos, Shares target,
                        QuoteWindowState window = QuoteWindowState::Normal) {
    return desired_quotes(c, fair, pos, target, window, /*spendable=*/100'000'000, /*sellable=*/1'000,
                          /*gross_headroom=*/100'000'000, /*visible_other_bid=*/0, /*visible_other_ask=*/0);
}

}  // namespace

TEST_CASE("desired_quotes: exact bid/ask/size for a flat book at target", "[mm][policy]") {
    const MarketMakerConfig c = base_config();
    const DesiredQuotes dq = quotes_at(c, /*fair=*/1'000, /*pos=*/0, /*target=*/0);

    REQUIRE(dq.bid.has_value());
    REQUIRE(dq.ask.has_value());
    // half=10, skew=0 -> bid 990, ask 1010, size base_size on both.
    CHECK(dq.bid->price == 990);
    CHECK(dq.ask->price == 1'010);
    CHECK(dq.bid->size == 6);
    CHECK(dq.ask->size == 6);
}

TEST_CASE("desired_quotes: a long position skews BOTH quotes down", "[mm][policy][skew]") {
    const MarketMakerConfig c = base_config();
    // 40 long, target 20 -> position-target = 20, skew = 0.5*20 = 10 ticks down.
    const DesiredQuotes dq = quotes_at(c, 1'000, /*pos=*/40, /*target=*/20);
    REQUIRE(dq.bid.has_value());
    REQUIRE(dq.ask.has_value());
    CHECK(dq.bid->price == 990 - 10);   // 980
    CHECK(dq.ask->price == 1'010 - 10);  // 1000: ask more attractive -> sell down
}

TEST_CASE("desired_quotes: below target skews BOTH quotes up", "[mm][policy][skew]") {
    const MarketMakerConfig c = base_config();
    // pos 0, target 20 -> position-target = -20, skew = -10 -> shift up.
    const DesiredQuotes dq = quotes_at(c, 1'000, /*pos=*/0, /*target=*/20);
    REQUIRE(dq.bid.has_value());
    REQUIRE(dq.ask.has_value());
    CHECK(dq.bid->price == 990 + 10);    // 1000: bid more attractive -> buy up
    CHECK(dq.ask->price == 1'010 + 10);  // 1020
}

TEST_CASE("desired_quotes: at max position the bid is dropped, ask persists", "[mm][policy][risk]") {
    const MarketMakerConfig c = base_config();
    const DesiredQuotes dq = quotes_at(c, 1'000, /*pos=*/60, /*target=*/0);
    CHECK_FALSE(dq.bid.has_value());  // no position headroom -> stop buying
    REQUIRE(dq.ask.has_value());
    CHECK(dq.ask->size == 6);
}

TEST_CASE("desired_quotes: no-short caps the ask at holdings", "[mm][policy][risk]") {
    const MarketMakerConfig c = base_config();
    // Only 3 sellable: ask size clamps to 3, bid unaffected.
    DesiredQuotes dq = desired_quotes(c, 1'000, /*pos=*/3, /*target=*/0, QuoteWindowState::Normal,
                                      100'000'000, /*sellable=*/3, 100'000'000, 0, 0);
    REQUIRE(dq.ask.has_value());
    CHECK(dq.ask->size == 3);
    // Zero sellable -> no ask at all.
    dq = desired_quotes(c, 1'000, 0, 0, QuoteWindowState::Normal, 100'000'000, /*sellable=*/0, 100'000'000, 0,
                        0);
    CHECK_FALSE(dq.ask.has_value());
}

TEST_CASE("desired_quotes: cash cap bounds the bid size", "[mm][policy][risk]") {
    const MarketMakerConfig c = base_config();
    // Only enough cash for 2 shares at bid 990.
    const DesiredQuotes dq = desired_quotes(c, 1'000, 0, 0, QuoteWindowState::Normal,
                                            /*spendable=*/2 * 990, /*sellable=*/0, 100'000'000, 0, 0);
    REQUIRE(dq.bid.has_value());
    CHECK(dq.bid->size == 2);
}

TEST_CASE("desired_quotes: maker discipline never crosses visible liquidity", "[mm][policy][maker]") {
    const MarketMakerConfig c = base_config();
    // Fair sits ABOVE the visible ask: the raw bid 990 would lift the 985
    // offer. Maker discipline clamps the bid to one tick inside (984) so it
    // rests rather than crosses; the ask (1010) is far from the bid and stays.
    DesiredQuotes dq = desired_quotes(c, 1'000, 0, 0, QuoteWindowState::Normal, 100'000'000, 1'000,
                                      100'000'000, /*visible_other_bid=*/970, /*visible_other_ask=*/985);
    REQUIRE(dq.bid.has_value());
    CHECK(dq.bid->price == 984);   // one tick below the visible ask -- still a maker
    REQUIRE(dq.ask.has_value());
    CHECK(dq.ask->price == 1'010);

    // A wide visible market never bites: the raw quotes rest untouched.
    dq = desired_quotes(c, 1'000, 0, 0, QuoteWindowState::Normal, 100'000'000, 1'000, 100'000'000,
                        /*visible_other_bid=*/900, /*visible_other_ask=*/1'100);
    REQUIRE(dq.bid.has_value());
    REQUIRE(dq.ask.has_value());
    CHECK(dq.bid->price == 990);
    CHECK(dq.ask->price == 1'010);
}

TEST_CASE("desired_quotes: PRE_MATCH widens the spread and cuts size", "[mm][policy][window]") {
    MarketMakerConfig c = base_config();
    c.pre_match_spread_mult = 3.0;
    c.pre_match_size_mult = 0.5;
    const DesiredQuotes dq = quotes_at(c, 1'000, 0, 0, QuoteWindowState::PreMatch);
    REQUIRE(dq.bid.has_value());
    REQUIRE(dq.ask.has_value());
    // half becomes 30, size 3.
    CHECK(dq.bid->price == 970);
    CHECK(dq.ask->price == 1'030);
    CHECK(dq.bid->size == 3);
    CHECK(dq.ask->size == 3);
}

TEST_CASE("desired_quotes: IN_MATCH and POST_RESULT pull quotes when configured", "[mm][policy][window]") {
    MarketMakerConfig c = base_config();
    c.pull_in_match = true;
    c.pull_post_result = true;
    CHECK_FALSE(quotes_at(c, 1'000, 0, 0, QuoteWindowState::InMatch).bid.has_value());
    CHECK_FALSE(quotes_at(c, 1'000, 0, 0, QuoteWindowState::InMatch).ask.has_value());
    CHECK_FALSE(quotes_at(c, 1'000, 0, 0, QuoteWindowState::PostResult).bid.has_value());
    CHECK_FALSE(quotes_at(c, 1'000, 0, 0, QuoteWindowState::PostResult).ask.has_value());

    // naive_windows() turns the responses off: IN_MATCH quotes normally.
    const MarketMakerConfig naive = c.naive_windows();
    const DesiredQuotes dq = quotes_at(naive, 1'000, 0, 0, QuoteWindowState::InMatch);
    REQUIRE(dq.bid.has_value());
    CHECK(dq.bid->price == 990);
}

TEST_CASE("OrderManager: fresh symbol places both sides", "[mm][ordermgr]") {
    OrderManager om;
    const MarketMakerConfig c = base_config();
    DesiredQuotes dq;
    dq.bid = Quote{990, 6};
    dq.ask = Quote{1'010, 6};

    const OrderManager::Actions a = om.reconcile("AAA", dq, c);
    CHECK(a.cancels.empty());
    REQUIRE(a.place_bid.size() == 1);
    REQUIRE(a.place_ask.size() == 1);
    CHECK(a.place_bid[0] == Quote{990, 6});

    om.on_placed("AAA", Side::Buy, 100, 990, 6, 6, false);
    om.on_placed("AAA", Side::Sell, 101, 1'010, 6, 6, false);
    REQUIRE(om.bid("AAA").has_value());
    CHECK(om.bid("AAA")->id == 100);
    CHECK(om.live_order_count() == 2);
}

TEST_CASE("OrderManager: a small requote keeps queue position; a big move replaces", "[mm][ordermgr]") {
    OrderManager om;
    const MarketMakerConfig c = base_config();  // tolerance 2 ticks, refresh 0.5
    DesiredQuotes dq;
    dq.bid = Quote{990, 6};
    om.reconcile("AAA", dq, c);
    om.on_placed("AAA", Side::Buy, 100, 990, 6, 6, false);

    // Within tolerance (1 tick) and full size -> keep: no cancel, no place.
    DesiredQuotes near;
    near.bid = Quote{991, 6};
    OrderManager::Actions a = om.reconcile("AAA", near, c);
    CHECK(a.cancels.empty());
    CHECK(a.place_bid.empty());
    CHECK(om.bid("AAA")->id == 100);  // untouched

    // Outside tolerance -> cancel and replace.
    DesiredQuotes far;
    far.bid = Quote{985, 6};
    a = om.reconcile("AAA", far, c);
    REQUIRE(a.cancels.size() == 1);
    CHECK(a.cancels[0] == 100);
    REQUIRE(a.place_bid.size() == 1);
}

TEST_CASE("OrderManager: a fill draining an order below the refresh floor triggers a replace",
          "[mm][ordermgr][race]") {
    OrderManager om;
    const MarketMakerConfig c = base_config();  // refresh 0.5 of size 6 -> floor 3
    DesiredQuotes dq;
    dq.bid = Quote{990, 6};
    om.reconcile("AAA", dq, c);
    om.on_placed("AAA", Side::Buy, 100, 990, 6, 6, false);

    // A fill lands BETWEEN reconcile passes: 4 of 6 taken, 2 remain (< floor 3).
    om.on_fill(100, 4);
    REQUIRE(om.bid("AAA").has_value());
    CHECK(om.bid("AAA")->remaining == 2);

    // Same desired price -> but remaining 2 < 0.5*6 -> cancel and re-place fresh.
    OrderManager::Actions a = om.reconcile("AAA", dq, c);
    REQUIRE(a.cancels.size() == 1);
    CHECK(a.cancels[0] == 100);
    REQUIRE(a.place_bid.size() == 1);
}

TEST_CASE("OrderManager: a fully-consumed order leaves an empty slot, re-placed next pass",
          "[mm][ordermgr][race]") {
    OrderManager om;
    const MarketMakerConfig c = base_config();
    DesiredQuotes dq;
    dq.ask = Quote{1'010, 6};
    om.reconcile("AAA", dq, c);
    om.on_placed("AAA", Side::Sell, 200, 1'010, 6, 6, false);

    om.on_fill(200, 6);  // fully filled while we weren't looking
    CHECK_FALSE(om.ask("AAA").has_value());
    CHECK(om.live_order_count() == 0);

    OrderManager::Actions a = om.reconcile("AAA", dq, c);
    CHECK(a.cancels.empty());
    REQUIRE(a.place_ask.size() == 1);  // slot empty -> place fresh
}

TEST_CASE("OrderManager: dropping a side cancels the live order", "[mm][ordermgr]") {
    OrderManager om;
    const MarketMakerConfig c = base_config();
    DesiredQuotes dq;
    dq.bid = Quote{990, 6};
    om.reconcile("AAA", dq, c);
    om.on_placed("AAA", Side::Buy, 100, 990, 6, 6, false);

    OrderManager::Actions a = om.reconcile("AAA", DesiredQuotes{}, c);  // want nothing
    REQUIRE(a.cancels.size() == 1);
    CHECK(a.cancels[0] == 100);
    CHECK_FALSE(om.bid("AAA").has_value());
}

TEST_CASE("OrderManager: cancel_all clears every live order across symbols", "[mm][ordermgr][killswitch]") {
    OrderManager om;
    const MarketMakerConfig c = base_config();
    for (const std::string& sym : {std::string("AAA"), std::string("BBB")}) {
        DesiredQuotes dq;
        dq.bid = Quote{990, 6};
        dq.ask = Quote{1'010, 6};
        om.reconcile(sym, dq, c);
        om.on_placed(sym, Side::Buy, sym == "AAA" ? 1 : 3, 990, 6, 6, false);
        om.on_placed(sym, Side::Sell, sym == "AAA" ? 2 : 4, 1'010, 6, 6, false);
    }
    CHECK(om.live_order_count() == 4);
    const std::vector<OrderId> ids = om.cancel_all();
    CHECK(ids.size() == 4);
    CHECK(om.live_order_count() == 0);
    CHECK(om.open_bid_notional() == 0);
}

TEST_CASE("PnlLedger: FIFO round trip realizes the spread exactly", "[mm][pnl]") {
    PnlLedger pnl;
    pnl.on_fill("AAA", Side::Buy, 990, 10, false);   // buy 10 @ 990
    pnl.on_fill("AAA", Side::Sell, 1'010, 6, false);  // sell 6 @ 1010 -> +20*6 = 120
    CHECK(pnl.realized() == 120);
    CHECK(pnl.position("AAA") == 4);
    CHECK(pnl.cash_flow() == -990 * 10 + 1'010 * 6);

    // Mark the 4 remaining lots at 1000 -> unrealized +10*4 = 40.
    std::map<Symbol, Price> marks{{"AAA", 1'000}};
    CHECK(pnl.mark_to_market(marks) == 40);
}

TEST_CASE("PnlLedger: FIFO consumes oldest lots first across several buys", "[mm][pnl]") {
    PnlLedger pnl;
    pnl.on_fill("AAA", Side::Buy, 100, 5, false);
    pnl.on_fill("AAA", Side::Buy, 200, 5, false);
    pnl.on_fill("AAA", Side::Sell, 300, 8, false);  // 5@100 (+200*5) + 3@200 (+100*3)
    CHECK(pnl.realized() == 200 * 5 + 100 * 3);
    CHECK(pnl.position("AAA") == 2);  // 2 left from the 200 lot
    std::map<Symbol, Price> marks{{"AAA", 200}};
    CHECK(pnl.mark_to_market(marks) == 0);
}

TEST_CASE("PnlLedger: adverse marks score against the settled price", "[mm][pnl][adverse]") {
    PnlLedger pnl;
    // The MM bought 10 @ 1000 right before a result, marked adverse. Price then
    // settles at 950: the MM was picked off for -50*10 = -500.
    pnl.on_fill("AAA", Side::Buy, 1'000, 10, /*adverse_marked=*/true);
    std::map<Symbol, Price> settled{{"AAA", 950}};
    CHECK(pnl.adverse_selection(settled) == -500);  // report-time view, marks still outstanding

    pnl.settle_adverse("AAA", 950);  // now clear them
    CHECK(pnl.adverse_selection(settled) == -500);  // already banked, same total

    // A non-adverse fill never contributes to the estimate.
    PnlLedger clean;
    clean.on_fill("BBB", Side::Buy, 1'000, 10, /*adverse_marked=*/false);
    CHECK(clean.adverse_selection({{"BBB", 900}}) == 0);
}

TEST_CASE("PnlLedger: a sell beyond held lots opens a short lot", "[mm][pnl]") {
    PnlLedger pnl;
    pnl.on_fill("AAA", Side::Sell, 1'000, 10, false);  // no prior lots: opens a short 10 @ 1'000
    CHECK(pnl.position("AAA") == -10);
    CHECK(pnl.cash_flow() == 1'000 * 10);
    CHECK(pnl.realized() == 0);  // opening a position realizes nothing yet

    // Marking at 900 (price fell, good for the short): unrealized +100*10.
    std::map<Symbol, Price> marks{{"AAA", 900}};
    CHECK(pnl.mark_to_market(marks) == 1'000);
}

TEST_CASE("PnlLedger: covering a short realizes the FIFO spread exactly",
          "[mm][pnl]") {
    PnlLedger pnl;
    pnl.on_fill("AAA", Side::Sell, 1'000, 10, false);  // short 10 @ 1'000
    pnl.on_fill("AAA", Side::Buy, 900, 6, false);       // cover 6 @ 900 -> +100*6 = 600
    CHECK(pnl.realized() == 600);
    CHECK(pnl.position("AAA") == -4);
    CHECK(pnl.cash_flow() == 1'000 * 10 - 900 * 6);

    // Buying MORE than the remaining short flips to a long lot.
    pnl.on_fill("AAA", Side::Buy, 800, 10, false);  // covers the last 4 @ 800 (+200*4=800), opens +6 long @ 800
    CHECK(pnl.realized() == 600 + 200 * 4);
    CHECK(pnl.position("AAA") == 6);
    std::map<Symbol, Price> marks{{"AAA", 800}};
    CHECK(pnl.mark_to_market(marks) == 0);  // the new long lot is exactly at the mark
}

TEST_CASE("RiskManager: max_additional_short matches custody::max_additional_short's own formula",
          "[mm][risk]") {
    const MarketMakerConfig c = base_config();
    RiskManager risk(c);
    MarginConfig margin_cfg;  // initial_buffer 0.5

    std::map<Symbol, Shares> positions;  // flat
    std::map<Symbol, Price> marks{{"AAA", 500}};
    const Cents cash = 1'000'000;

    // Same numbers as the custody::max_additional_short cross-check test
    // (test_margin_engine.cpp "09"): equity 1'000'000, price 500, buffer 0.5
    // -> floor((1'000'000/1.5)/500) = 1'333.
    CHECK(risk.max_additional_short("AAA", cash, positions, marks, margin_cfg) == 1'333);

    // Existing short liability in another symbol eats into the budget the
    // same way the ledger's own formula does.
    positions["BBB"] = -10;
    marks["BBB"] = 100;  // existing short liability 1'000, cash already reflects the sale (+1'000)
    const Cents cash_after_short = 11'000;
    CHECK(risk.max_additional_short("AAA", cash_after_short, positions, marks, margin_cfg) == 11);

    // No known mark for the symbol: no headroom estimate possible.
    CHECK(risk.max_additional_short("ZZZ", cash, positions, marks, margin_cfg) == 0);
}

TEST_CASE("RiskManager: the kill switch latches at the loss limit and fires once", "[mm][risk][killswitch]") {
    MarketMakerConfig c = base_config();
    c.loss_limit = 1'000;
    RiskManager risk(c);
    CHECK_FALSE(risk.check_kill_switch(-999));  // not yet
    CHECK_FALSE(risk.halted());
    CHECK(risk.check_kill_switch(-1'000));  // crosses -> fires
    CHECK(risk.halted());
    CHECK_FALSE(risk.check_kill_switch(-5'000));  // already fired -> false, still halted
    CHECK(risk.halted());
    risk.restart();
    CHECK_FALSE(risk.halted());
}

TEST_CASE("RiskManager: unwind thresholds and gross exposure", "[mm][risk]") {
    const MarketMakerConfig c = base_config();  // max 60, trigger .8, release .6
    RiskManager risk(c);
    CHECK(risk.unwind_trigger() == 48);
    CHECK(risk.unwind_release_target() == 36);
    std::map<Symbol, Shares> pos{{"AAA", 40}, {"BBB", -0}};
    std::map<Symbol, Price> marks{{"AAA", 1'000}};
    CHECK(risk.gross_exposure(pos, marks) == 40'000);
}

TEST_CASE("FixtureCalendar: window transitions around a kickoff", "[mm][calendar][window]") {
    std::vector<Fixture> fixtures = {
        Fixture{1, 1, "AAA", "BBB", 10'000},
    };
    FixtureCalendar cal(fixtures);
    CHECK(cal.seconds_to_kickoff("AAA", 0) == 10'000);
    CHECK_FALSE(cal.in_match("AAA", 0));
    CHECK_FALSE(cal.in_match("AAA", 9'999));
    CHECK(cal.in_match("AAA", 10'000));  // kicked off, no result yet
    CHECK(cal.in_match("BBB", 10'500));

    cal.on_result("AAA", "BBB");  // result lands
    CHECK_FALSE(cal.in_match("AAA", 10'500));
    // No further fixtures -> "infinitely far", never PRE_MATCH again.
    CHECK(cal.seconds_to_kickoff("AAA", 10'500) == std::numeric_limits<std::int64_t>::max());
}

TEST_CASE("MarketMakerEngine: window state machine walks NORMAL->PRE->IN->POST->NORMAL",
          "[mm][engine][window]") {
    MarketMakerConfig c = base_config();
    c.pre_match_window_s = 3'600;        // 1h pre-match
    c.post_result_settle_rounds = 1;
    c.post_result_min_trades = 100;      // force the round-based exit
    std::vector<Fixture> fixtures = {Fixture{1, 1, "AAA", "BBB", 100'000}};
    MarketMakerEngine mm(c, fixtures, /*total_gameweeks=*/1, /*verbose=*/false);

    mm.begin_round(1);
    CHECK(mm.window_state("AAA", 90'000) == QuoteWindowState::Normal);   // >1h out
    CHECK(mm.window_state("AAA", 98'000) == QuoteWindowState::PreMatch);  // within 1h
    CHECK(mm.window_state("AAA", 100'050) == QuoteWindowState::InMatch);  // kicked off

    mm.on_result("AAA", "BBB");
    CHECK(mm.window_state("AAA", 100'100) == QuoteWindowState::PostResult);
}

TEST_CASE("MarketMakerEngine: kill switch cancels everything and halts the engine",
          "[mm][engine][killswitch]") {
    MarketMakerConfig c = base_config();
    c.loss_limit = 5'000;
    c.pull_in_match = false;
    std::vector<Fixture> fixtures = {Fixture{1, 1, "AAA", "BBB", 10'000'000}};  // far off
    MarketMakerEngine mm(c, fixtures, 1, false);

    // A visible market so the MM quotes a two-sided market after seeding.
    std::vector<QuoteObservation> obs = {QuoteObservation{"AAA", 1'000, /*bid=*/990, /*ask=*/1'010, 30, 30}};
    mm.on_trade("AAA", 1'000);
    mm.begin_round(1);

    // Seed the engine's cash baseline, then quote once so orders rest.
    MarketMakerDecision seed =
        mm.initial_inventory({QuoteObservation{"AAA", 1'000, 0, 2'000, 0, 100}}, 1'000'000);
    REQUIRE(seed.orders.size() == 1);
    const Qty seeded = seed.orders[0].qty;
    mm.on_own_fill("AAA", Side::Buy, 1'000, seeded, 0, /*taker=*/true, /*now=*/0);

    std::map<Symbol, Shares> pos{{"AAA", seeded}};
    MarketMakerDecision d1 = mm.decide(0, obs, pos, 1'000'000 - 1'000 * seeded);
    // Simulate the harness placing every quote d1 asked for (rested in full).
    OrderId next_id = 500;
    for (const OrderIntent& o : d1.orders) {
        mm.on_order_placed(o.symbol, o.side, next_id++, o.limit_price, o.qty, o.qty);
    }
    CHECK(mm.live_order_count() >= 1);

    // Now crater the mark so session P&L blows through -5,000 and re-decide.
    mm.on_trade("AAA", 100);  // huge unrealized loss on the long position
    std::map<Symbol, Shares> pos2{{"AAA", seeded}};
    MarketMakerDecision d2 = mm.decide(0, obs, pos2, 1'000'000 - 1'000 * seeded);

    CHECK_FALSE(d2.cancels.empty());       // cancelled the resting order(s)
    CHECK(d2.orders.empty());              // placed nothing
    CHECK(mm.halted());
    CHECK(mm.live_order_count() == 0);

    // Halted stays halted: another decide produces no orders.
    MarketMakerDecision d3 = mm.decide(0, obs, pos2, 1'000'000 - 1'000 * seeded);
    CHECK(d3.orders.empty());
    CHECK(mm.report({{"AAA", 100}}).kill_switch_fired);
}

TEST_CASE("MarketMakerEngine: an oversized position triggers a logged taker unwind",
          "[mm][engine][unwind]") {
    MarketMakerConfig c = base_config();
    c.pull_in_match = false;
    c.unwind_cross_ticks = 5;
    std::vector<Fixture> fixtures = {Fixture{1, 1, "AAA", "BBB", 10'000'000}};
    MarketMakerEngine mm(c, fixtures, 1, /*verbose=*/false);

    mm.on_trade("AAA", 1'000);
    mm.begin_round(1);
    mm.initial_inventory({}, 1'000'000);  // starting cash, no seed
    // Drive the position to 50 (>= trigger 48) via a buy fill.
    mm.on_own_fill("AAA", Side::Buy, 1'000, 50, 0, /*taker=*/true, 0);

    // A visible bid at 995 to hit.
    std::vector<QuoteObservation> obs = {QuoteObservation{"AAA", 1'000, /*bid=*/995, /*ask=*/1'005, 20, 20}};
    std::map<Symbol, Shares> pos{{"AAA", 50}};
    MarketMakerDecision d = mm.decide(0, obs, pos, 1'000'000 - 1'000 * 50);

    // One aggressive sell to reduce toward release target 36: reduce = 50-36 = 14.
    REQUIRE(d.orders.size() >= 1);
    const OrderIntent& unwind = d.orders.front();
    CHECK(unwind.side == Side::Sell);
    CHECK(unwind.qty == 14);
    CHECK(unwind.limit_price == 995 - 5);  // hittable_bid - cross_ticks
    CHECK(mm.report({{"AAA", 1'000}}).unwinds == 1);
    // The unwind was logged as a critical event even without verbose.
    bool logged = false;
    for (const std::string& line : d.log) {
        if (line.find("UNWIND") != std::string::npos) logged = true;
    }
    CHECK(logged);
}

TEST_CASE("MarketMakerEngine: decide throws on a ledger/engine position divergence",
          "[mm][engine][differential]") {
    const MarketMakerConfig c = base_config();
    std::vector<Fixture> fixtures = {Fixture{1, 1, "AAA", "BBB", 10'000'000}};
    MarketMakerEngine mm(c, fixtures, 1, false);
    mm.on_trade("AAA", 1'000);
    mm.begin_round(1);
    mm.initial_inventory({}, 1'000'000);

    // The ledger claims a position the engine never saw a fill for -> throw.
    std::vector<QuoteObservation> obs = {QuoteObservation{"AAA", 1'000, 0, 0, 0, 0}};
    std::map<Symbol, Shares> lying{{"AAA", 7}};
    CHECK_THROWS(mm.decide(0, obs, lying, 1'000'000));
}

TEST_CASE("MarketMakerConfig::naive_windows drops the window defenses only", "[mm][config]") {
    MarketMakerConfig c = base_config();
    c.pull_in_match = true;
    c.pre_match_spread_mult = 3.0;
    c.post_result_min_trades = 5;
    const MarketMakerConfig naive = c.naive_windows();
    CHECK_FALSE(naive.pull_in_match);
    CHECK_FALSE(naive.pull_post_result);
    CHECK(naive.pre_match_spread_mult == 1.0);
    CHECK(naive.post_result_spread_mult == 1.0);
    // Everything OTHER than the window responses is untouched -- the naive and
    // tuned runs share the same spread/skew/risk and mark fills identically, so
    // only the defenses differ (plan 2.7).
    CHECK(naive.base_half_spread == c.base_half_spread);
    CHECK(naive.skew_ticks_per_share == c.skew_ticks_per_share);
    CHECK(naive.post_result_min_trades == c.post_result_min_trades);
    CHECK(naive.loss_limit == c.loss_limit);
}
