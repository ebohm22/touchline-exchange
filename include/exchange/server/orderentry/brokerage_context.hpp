#pragma once

#include <atomic>

#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/price_oracle.hpp"

namespace exchange::server::orderentry {

// The brokerage dependencies injected into the order-entry gateway. When the
// pointer passed to a connection/server is null, the gateway runs account-free
// exactly as it did pre-Phase-6 (used by transport unit tests). When present,
// connections require authentication, attribute their fills into the ledger,
// reject short sells, and refuse new orders once the season is frozen.
//
// It is a bundle of non-owning pointers so it can grow phase by phase without
// churning the connection constructor. The season-end freeze is exposed as a
// bare atomic<bool>* (owned by SeasonController in server_app) rather than the
// controller type, so server_orderentry needs no dependency on server_app.
struct BrokerageContext {
    custody::AccountRegistry* registry = nullptr;
    custody::CustodyLedger* ledger = nullptr;
    const custody::PriceOracle* prices = nullptr;   // values net worth; 6e supplies the live cache
    const std::atomic<bool>* frozen = nullptr;      // season-end freeze gate; 6g
};

}  // namespace exchange::server::orderentry
