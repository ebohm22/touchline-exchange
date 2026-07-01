// Listing math specification: deterministic, integer
// share counts and opening prices from a club's real-world data.

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/config.hpp"
#include "exchange/custody/listing_book.hpp"

using namespace exchange::custody;

TEST_CASE("01 total_shares is stadium capacity divided by the divisor", "[listing]") {
    ListingParams params;  // divisor 50
    REQUIRE(total_shares(ClubConfig{"ARS", "Arsenal", 84, 60'000}, params) == 1'200);
    REQUIRE(total_shares(ClubConfig{"BUR", "Burnley", 24, 21'000}, params) == 420);
}

TEST_CASE("02 opening_price is base plus last-season points times the step", "[listing]") {
    ListingParams params;  // base 500, step 10
    REQUIRE(opening_price(ClubConfig{"ARS", "Arsenal", 84, 60'000}, params) == 500 + 84 * 10);
    REQUIRE(opening_price(ClubConfig{"BUR", "Burnley", 24, 21'000}, params) == 500 + 24 * 10);
}

TEST_CASE("03 a stronger last season opens at a higher price", "[listing]") {
    ListingParams params;
    const auto strong = opening_price(ClubConfig{"MCI", "Man City", 91, 53'000}, params);
    const auto weak = opening_price(ClubConfig{"LUT", "Luton", 26, 12'000}, params);
    REQUIRE(strong > weak);
}
