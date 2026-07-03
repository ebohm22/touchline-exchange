#include "exchange/observer/season_event.hpp"

#include <utility>

namespace exchange::observer {

SeasonEvent account_created_event(std::int64_t ts, custody::AccountId account, std::string name,
                                  custody::Cents starting_cash, bool is_house) {
    SeasonEvent event;
    event.type = SeasonEventType::AccountCreated;
    event.ts = ts;
    event.account_id = account;
    event.account_name = std::move(name);
    event.starting_cash = starting_cash;
    event.is_house = is_house;
    return event;
}

SeasonEvent listing_event(std::int64_t ts, custody::Symbol symbol, std::string club_name,
                          custody::Shares issued_shares, exchange::Price opening_price) {
    SeasonEvent event;
    event.type = SeasonEventType::Listing;
    event.ts = ts;
    event.symbol = std::move(symbol);
    event.club_name = std::move(club_name);
    event.issued_shares = issued_shares;
    event.opening_price = opening_price;
    return event;
}

SeasonEvent trade_event(std::int64_t ts, std::uint32_t gameweek, custody::Symbol symbol,
                        exchange::Price price, exchange::Qty qty, custody::AccountId buyer,
                        custody::AccountId seller, exchange::Side taker_side, custody::Cents fee,
                        custody::Cents pool_diversion) {
    SeasonEvent event;
    event.type = SeasonEventType::Trade;
    event.ts = ts;
    event.gameweek = gameweek;
    event.symbol = std::move(symbol);
    event.trade_price = price;
    event.trade_qty = qty;
    event.buyer_id = buyer;
    event.seller_id = seller;
    event.taker_side = taker_side;
    // Only emitted when non-zero, so a an economy-off trade records
    // no fee/diversion keys at all and stays byte-for-byte identical.
    if (fee != 0) event.fee = fee;
    if (pool_diversion != 0) event.pool_diversion = pool_diversion;
    return event;
}

SeasonEvent dividend_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                           custody::Symbol symbol, custody::Cents per_share, custody::Shares shares,
                           custody::Cents amount) {
    SeasonEvent event;
    event.type = SeasonEventType::Dividend;
    event.ts = ts;
    event.gameweek = gameweek;
    event.account_id = account;
    event.symbol = std::move(symbol);
    event.per_share = per_share;
    event.shares = shares;
    event.amount = amount;
    return event;
}

SeasonEvent match_result_event(std::int64_t ts, std::uint32_t gameweek, custody::Symbol home,
                               custody::Symbol away, int home_score, int away_score) {
    SeasonEvent event;
    event.type = SeasonEventType::MatchResult;
    event.ts = ts;
    event.gameweek = gameweek;
    event.home_club = std::move(home);
    event.away_club = std::move(away);
    event.home_score = home_score;
    event.away_score = away_score;
    return event;
}

SeasonEvent gameweek_boundary_event(std::int64_t ts, std::uint32_t gameweek,
                                    custody::Cents pool_balance) {
    SeasonEvent event;
    event.type = SeasonEventType::GameweekBoundary;
    event.ts = ts;
    event.gameweek = gameweek;
    // Only emitted when non-zero so an economy-off boundary records no key.
    if (pool_balance != 0) event.pool_balance = pool_balance;
    return event;
}

SeasonEvent relegation_settlement_event(std::int64_t ts, std::uint32_t gameweek,
                                        custody::AccountId account, custody::Symbol symbol,
                                        custody::Shares shares, custody::Cents amount) {
    SeasonEvent event;
    event.type = SeasonEventType::RelegationSettlement;
    event.ts = ts;
    event.gameweek = gameweek;
    event.account_id = account;
    event.symbol = std::move(symbol);
    event.shares = shares;
    event.amount = amount;
    return event;
}

SeasonEvent margin_call_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                              custody::Cents equity, custody::Cents short_liability) {
    SeasonEvent event;
    event.type = SeasonEventType::MarginCall;
    event.ts = ts;
    event.gameweek = gameweek;
    event.account_id = account;
    event.equity = equity;
    event.short_liability = short_liability;
    return event;
}

SeasonEvent forced_liquidation_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                                     custody::Symbol symbol, exchange::Price price, exchange::Qty qty) {
    SeasonEvent event;
    event.type = SeasonEventType::ForcedLiquidation;
    event.ts = ts;
    event.gameweek = gameweek;
    event.account_id = account;
    event.symbol = std::move(symbol);
    event.trade_price = price;
    event.trade_qty = qty;
    return event;
}

SeasonEvent insolvency_event(std::int64_t ts, std::uint32_t gameweek, custody::AccountId account,
                             custody::Cents equity) {
    SeasonEvent event;
    event.type = SeasonEventType::Insolvency;
    event.ts = ts;
    event.gameweek = gameweek;
    event.account_id = account;
    event.equity = equity;
    return event;
}

}  // namespace exchange::observer
