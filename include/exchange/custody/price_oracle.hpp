#pragma once

#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

namespace exchange::custody {

// The one thing net_worth() needs beyond the ledger's own state: the current
// price of a symbol. Kept as a tiny interface so the ledger has no dependency on
// the market-data stack -- LastTradeCache implements it by observing
// the public Phase 3 feed, and tests supply a trivial map-backed double.
//
// Returning a price for an unknown symbol is a legitimate "no market yet" case:
// implementations return the symbol's seeded opening price, or 0 if truly
// unknown. It must never throw.
class PriceOracle {
public:
    virtual ~PriceOracle() = default;
    virtual exchange::Price last_price(const Symbol& symbol) const = 0;
};

}  // namespace exchange::custody
