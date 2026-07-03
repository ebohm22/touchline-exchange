#include "exchange/custody/listing_book.hpp"

namespace exchange::custody {

Shares total_shares(const ClubConfig& club, const ListingParams& params) {
    const std::int64_t divisor = params.share_divisor > 0 ? params.share_divisor : 1;
    return club.capacity / divisor;
}

exchange::Price opening_price(const ClubConfig& club, const ListingParams& params) {
    return static_cast<exchange::Price>(params.base_opening_price +
                                        club.last_season_points * params.point_price_step);
}

Cents total_market_cap(const std::vector<ClubConfig>& clubs, const ListingParams& params) {
    Cents total = 0;
    for (const ClubConfig& club : clubs) {
        total += notional_cents(opening_price(club, params), total_shares(club, params));
    }
    return total;
}

std::int64_t recommend_share_divisor(const std::vector<ClubConfig>& clubs, const ListingParams& params,
                                     Cents target_market_cap) {
    if (target_market_cap <= 0) return params.share_divisor > 0 ? params.share_divisor : 1;
    // At divisor 1 the market cap is Σ opening_price * capacity; the cap scales
    // as 1/divisor, so the divisor that lands ~= target is that base over the
    // target, rounded and floored at 1.
    ListingParams unscaled = params;
    unscaled.share_divisor = 1;
    const Cents base = total_market_cap(clubs, unscaled);
    const std::int64_t divisor =
        static_cast<std::int64_t>(static_cast<double>(base) / static_cast<double>(target_market_cap) + 0.5);
    return divisor < 1 ? 1 : divisor;
}

}  // namespace exchange::custody
