#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "exchange/custody/types.hpp"

// The foundational type: ONE flat, well-typed event struct
// covering every kind of thing the season dashboard renders, so the whole
// season is a single ordered, sequenced log -- not four separate subsystem
// queries stitched together after the fact. Current state is never the source
// of truth; the recording is, and every view is a projection over it
// (see projections.hpp).
//
// Two deliberate extensions over the plan's sketch:
//   - AccountCreated + Listing events carry the season's INITIAL conditions
//     (starting cash, issuance, opening price). Without them the log alone
//     could not answer "what is anyone's cash / who holds what / what was the
//     price before the first trade" -- initial state is just the earliest
//     events, in the same stream (event-sourcing applied consistently, 1.1).
//   - RelegationSettlement covers the season-end cash-out
//     (SeasonController::settle_relegation), which moves money and shares
//     without a trade; omitting it would make every final-state projection
//     silently diverge from the real ledger.
namespace exchange::observer {

enum class SeasonEventType {
    AccountCreated,        // a broker (or the house) came into existence
    Listing,               // a club IPO'd: issuance to the house at the opening price
    Trade,                 // one (resting, incoming) match, both account sides identified
    Dividend,              // one account's payout for one symbol at a gameweek
    MatchResult,           // one fixture's final score
    GameweekBoundary,      // gameweek N fully settled (results delivered, dividends paid)
    RelegationSettlement,  // season end: one holder's relegated position cashed out / written off
    // Purely additive, same flat-struct architecture:
    MarginCall,            // an account's short crossed into maintenance breach
    ForcedLiquidation,     // one incremental buy-to-cover submitted on an account's behalf
    Insolvency,            // liquidation exhausted every short and equity is still negative
};

// Kept as one flat struct, optional-typed per event kind, rather
// than a class hierarchy: flatness is what keeps a single sequenced log (and
// therefore a single scrub bar) coherent, and keeps the JSONL codec trivial.
struct SeasonEvent {
    SeasonEventType type{};
    std::uint64_t sequence = 0;  // global, monotonic, recorder-assigned (1-based)
    std::int64_t ts = 0;         // simulated-clock epoch seconds (deterministic per seed)
    std::optional<std::uint32_t> gameweek;  // absent on pre-season events

    // AccountCreated (account_id doubles as the Dividend/Relegation recipient)
    std::optional<custody::AccountId> account_id;
    std::optional<std::string> account_name;
    std::optional<custody::Cents> starting_cash;
    std::optional<bool> is_house;

    // Listing (symbol is shared by Trade / Dividend / RelegationSettlement)
    std::optional<custody::Symbol> symbol;
    std::optional<std::string> club_name;
    std::optional<custody::Shares> issued_shares;
    std::optional<exchange::Price> opening_price;

    // Trade
    std::optional<custody::AccountId> buyer_id;
    std::optional<custody::AccountId> seller_id;
    std::optional<exchange::Price> trade_price;
    std::optional<exchange::Qty> trade_qty;
    std::optional<exchange::Side> taker_side;  // aggressor direction, for the tape

    // Dividend / RelegationSettlement money movement
    std::optional<custody::Cents> amount;     // cents credited to account_id
    std::optional<custody::Cents> per_share;  // dividend rate (Dividend only)
    std::optional<custody::Shares> shares;    // record-date holding / settled quantity

    // MatchResult
    std::optional<custody::Symbol> home_club;
    std::optional<custody::Symbol> away_club;
    std::optional<int> home_score;
    std::optional<int> away_score;

    // MarginCall / Insolvency (account_id + symbol are shared with
    // the fields above; ForcedLiquidation reuses trade_price/trade_qty for
    // the incremental buy-to-cover's price/qty rather than new fields).
    std::optional<custody::Cents> equity;           // MarginCall, Insolvency
    std::optional<custody::Cents> short_liability;  // MarginCall

    // Closed economy. On a Trade: `fee` is the per-side
    // transaction fee (each of buyer/seller paid it) and `pool_diversion` is the
    // extra routed to the pool when the seller is the house -- absent/zero on a
    // an economy-off recording, so those events replay unchanged. On a
    // GameweekBoundary: `pool_balance` snapshots the DividendPool at that stop,
    // the source for the pool-over-time panel and a cross-check anchor.
    std::optional<custody::Cents> fee;             // Trade
    std::optional<custody::Cents> pool_diversion;  // Trade (house sell only)
    std::optional<custody::Cents> pool_balance;    // GameweekBoundary

    friend bool operator==(const SeasonEvent&, const SeasonEvent&) = default;
};

// Factory helpers: each hook site in the harness states exactly (and only)
// the fields its event kind carries, so a malformed event is a compile-time
// shape error at the call site rather than a runtime surprise in a projection.
SeasonEvent account_created_event(std::int64_t ts, custody::AccountId account,
                                  std::string name, custody::Cents starting_cash,
                                  bool is_house);
SeasonEvent listing_event(std::int64_t ts, custody::Symbol symbol, std::string club_name,
                          custody::Shares issued_shares, exchange::Price opening_price);
// fee is the per-side transaction fee both counterparties paid; pool_diversion
// is the extra routed to the pool on a house IPO sale (0 otherwise). Both
// default to 0, so a caller with the economy off records a an economy-off trade.
SeasonEvent trade_event(std::int64_t ts, std::uint32_t gameweek, custody::Symbol symbol,
                        exchange::Price price, exchange::Qty qty, custody::AccountId buyer,
                        custody::AccountId seller, exchange::Side taker_side,
                        custody::Cents fee = 0, custody::Cents pool_diversion = 0);
SeasonEvent dividend_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                           custody::Symbol symbol, custody::Cents per_share,
                           custody::Shares shares, custody::Cents amount);
SeasonEvent match_result_event(std::int64_t ts, std::uint32_t gameweek, custody::Symbol home,
                               custody::Symbol away, int home_score, int away_score);
// pool_balance snapshots the DividendPool at this boundary (0 == economy off).
SeasonEvent gameweek_boundary_event(std::int64_t ts, std::uint32_t gameweek,
                                    custody::Cents pool_balance = 0);
SeasonEvent relegation_settlement_event(std::int64_t ts, std::uint32_t gameweek,
                                        custody::AccountId account, custody::Symbol symbol,
                                        custody::Shares shares, custody::Cents amount);

// Margin-event factories.
SeasonEvent margin_call_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                              custody::Cents equity, custody::Cents short_liability);
SeasonEvent forced_liquidation_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                                     custody::Symbol symbol, exchange::Price price, exchange::Qty qty);
SeasonEvent insolvency_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                             custody::Cents equity);

}  // namespace exchange::observer
