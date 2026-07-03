#pragma once

#include <atomic>
#include <string>

#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/margin_engine.hpp"
#include "exchange/custody/price_oracle.hpp"

namespace exchange::server::orderentry {

// The brokerage dependencies injected into the order-entry gateway. When the
// pointer passed to a connection/server is null, the gateway runs account-free
// exactly as it did pre-Phase-6 (used by transport unit tests). When present,
// connections require authentication, attribute their fills into the ledger,
// gate sells beyond held position through margin (see below), and
// refuse new orders once the season is frozen.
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
    // When null, shorting is disabled entirely (a sell beyond held
    // position is rejected "insufficient_shares"). When set, a sell beyond
    // held position is gated by initial margin and the
    // aggregate short-interest cap instead of refused outright.
    const custody::MarginConfig* margin_config = nullptr;
    // Continuous mark-to-market + breach/insolvency state. When set,
    // a new order from an insolvent account is refused ("account_insolvent").
    custody::MarginEngine* margin_engine = nullptr;
    // The LIQUIDATOR_ACCOUNT session's credential. A session
    // authenticating as LIQUIDATOR_ACCOUNT is checked against this directly
    // (never through AccountRegistry -- the liquidator is a reserved actor,
    // not a broker) as long as this pointer is non-null; null means the
    // liquidator cannot authenticate at all (forced liquidation disabled).
    const std::string* liquidator_token = nullptr;
};

}  // namespace exchange::server::orderentry
