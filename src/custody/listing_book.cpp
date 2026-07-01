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

}  // namespace exchange::custody
