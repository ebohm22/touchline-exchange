#pragma once

#include <optional>

#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/margin_engine.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

namespace exchange::custody {

// The one thing next_order() needs beyond the ledger/engine's own state: the
// current best ask for a symbol, to bound the liquidation's marketable limit
// price. Kept as a tiny interface (same pattern as PriceOracle) so this stays
// decoupled from the market-data stack; production wires it to the live book,
// tests to a trivial map double. nullopt means the book has no resting ask at
// all (thin/empty) -- next_order() then declines to act rather than fall back
// to an unbounded price.
class BestAskOracle {
public:
    virtual ~BestAskOracle() = default;
    virtual std::optional<exchange::Price> best_ask(const Symbol& symbol) const = 0;
};

struct LiquidationOrder {
    Symbol symbol;
    exchange::Qty qty;
    exchange::Price limit_price;  // marketable limit, bounded -- never an unbounded market order
};

// The pure decision core for forced liquidation (plan 2.4): given a
// breached account, which short to close first (largest liability), how
// large an order, and at what bounded price -- transport-agnostic, mirroring
// this project's existing split between a pure decision core (MarketMaker,
// in sim_core) and its transport shell (MarketMakerParticipant, in
// sim_runner). The actual order-submission wiring (a real gateway session,
// authenticated as LIQUIDATOR_ACCOUNT, live or simulated) is a thin shell
// around this class, not implemented here.
class LiquidationExecutor {
public:
    LiquidationExecutor(CustodyLedger& ledger, MarginEngine& engine, const BestAskOracle& asks, MarginConfig cfg);

    // The next incremental order to submit for `account`, or nullopt if there
    // is nothing left to do: the account is no longer breached (done), it
    // holds no short at all, or every shorted symbol's book is too thin to
    // bound a price (declines to act rather than risk an absurd fill -- a
    // visible failure, not a silent one).
    std::optional<LiquidationOrder> next_order(AccountId account) const;

    // Called by the transport shell once a submitted order has settled
    // (fully or partially filled) and the ledger/engine already reflect it.
    // Re-marks the account; if every shortable position is closed
    // (short_liability == 0) and equity is STILL negative, this is the
    // insolvency floor (2.4) -- marks the account insolvent via the engine, a
    // defined terminal state with no path back.
    void on_fill_settled(AccountId account);

private:
    CustodyLedger& ledger_;
    MarginEngine& engine_;
    const BestAskOracle& asks_;
    MarginConfig cfg_;
};

}  // namespace exchange::custody
