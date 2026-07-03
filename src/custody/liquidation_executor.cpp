#include "exchange/custody/liquidation_executor.hpp"

#include <algorithm>
#include <cmath>

namespace exchange::custody {

LiquidationExecutor::LiquidationExecutor(CustodyLedger& ledger, MarginEngine& engine, const BestAskOracle& asks,
                                         MarginConfig cfg)
    : ledger_(ledger), engine_(engine), asks_(asks), cfg_(cfg) {}

std::optional<LiquidationOrder> LiquidationExecutor::next_order(AccountId account) const {
    const MarginState st = engine_.state(account);
    if (!st.breached) return std::nullopt;

    // Largest short liability first (2.4's "simplest defensible policy"),
    // ranked by the CURRENTLY ASKED price (not the engine's own mark) since
    // that is what this decision actually needs to act on -- a symbol with no
    // resting ask right now is skipped, not chosen and then failed.
    Symbol target;
    Shares target_qty = 0;
    Cents best_liability = -1;
    for (const auto& pos : ledger_.all_positions(account)) {
        if (pos.qty >= 0) continue;
        const auto ask = asks_.best_ask(pos.symbol);
        if (!ask.has_value()) continue;
        const Cents liability = notional_cents(*ask, -pos.qty);
        if (liability > best_liability) {
            best_liability = liability;
            target = pos.symbol;
            target_qty = -pos.qty;
        }
    }
    if (best_liability < 0) return std::nullopt;  // breached, but nothing liquidatable right now

    const auto chunk =
        static_cast<Shares>(std::ceil(static_cast<double>(target_qty) * cfg_.liquidation_chunk_fraction));
    const Shares qty = std::max<Shares>(1, std::min(chunk, target_qty));
    const exchange::Price limit_price = *asks_.best_ask(target) + static_cast<exchange::Price>(cfg_.liquidation_bound_ticks);
    return LiquidationOrder{target, static_cast<exchange::Qty>(qty), limit_price};
}

void LiquidationExecutor::on_fill_settled(AccountId account) {
    const MarginState st = engine_.state(account);
    // Every shortable position is closed but equity is still negative -- a gap
    // through the margin (2.4). Defined terminal state, no path back.
    if (st.short_liability == 0 && st.equity < 0) {
        engine_.mark_insolvent(account);
    }
}

}  // namespace exchange::custody
