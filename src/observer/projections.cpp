#include "exchange/observer/projections.hpp"

#include <algorithm>

namespace exchange::observer {

namespace {

// The shared single-pass accumulator: cash, holdings and last prices evolve
// event by event exactly the way the real ledger + LastTradeCache evolve them.
struct LedgerState {
    struct AccountState {
        std::string name;
        custody::Cents cash = 0;
        bool is_house = false;
    };
    std::map<custody::AccountId, AccountState> accounts;
    HoldingsMatrix holdings;
    std::map<custody::Symbol, exchange::Price> last_price;
    // The DividendPool, evolved exactly the way the real ledger does:
    // fees + house diversion flow IN on a trade, dividend movements flow the
    // account_delta OUT (negative for a short pay-in-lieu, i.e. flow in). Zero
    // throughout a an economy-off recording (no fee/diversion/pool events).
    custody::Cents pool = 0;

    void apply(const SeasonEvent& event) {
        switch (event.type) {
            case SeasonEventType::AccountCreated: {
                AccountState account;
                account.name = event.account_name.value_or("");
                account.cash = event.starting_cash.value_or(0);
                account.is_house = event.is_house.value_or(false);
                accounts[event.account_id.value_or(custody::NO_ACCOUNT)] = std::move(account);
                break;
            }
            case SeasonEventType::Listing: {
                const custody::Symbol symbol = event.symbol.value_or("");
                last_price[symbol] = event.opening_price.value_or(0);
                // Issuance goes to the house -- the one account flagged is_house.
                for (auto& [id, account] : accounts) {
                    if (account.is_house) {
                        holdings[id][symbol] += event.issued_shares.value_or(0);
                        break;
                    }
                }
                break;
            }
            case SeasonEventType::Trade: {
                const custody::Symbol symbol = event.symbol.value_or("");
                const exchange::Price price = event.trade_price.value_or(0);
                const custody::Shares qty = event.trade_qty.value_or(0);
                const custody::Cents notional = custody::notional_cents(price, qty);
                const custody::AccountId buyer = event.buyer_id.value_or(custody::NO_ACCOUNT);
                const custody::AccountId seller = event.seller_id.value_or(custody::NO_ACCOUNT);
                // Each side pays the transaction fee; the house's IPO
                // sale additionally diverts to the pool. Both default to 0, so a
                // an economy-off trade replays exactly as before. This mirrors
                // CustodyLedger::apply_account_fill to the cent, which is what
                // keeps these projections equal to the real ledger.
                const custody::Cents fee = event.fee.value_or(0);
                const custody::Cents diversion = event.pool_diversion.value_or(0);
                accounts[buyer].cash -= notional + fee;
                holdings[buyer][symbol] += qty;
                accounts[seller].cash += notional - fee - diversion;
                holdings[seller][symbol] -= qty;
                pool += 2 * fee + diversion;
                last_price[symbol] = price;
                break;
            }
            case SeasonEventType::Dividend: {
                // account_delta: >0 pays a long FROM the pool, <0 collects a
                // short's pay-in-lieu INTO it -- the conserving settle_dividend.
                const custody::Cents amount = event.amount.value_or(0);
                accounts[event.account_id.value_or(custody::NO_ACCOUNT)].cash += amount;
                pool -= amount;
                break;
            }
            case SeasonEventType::RelegationSettlement: {
                const custody::AccountId account = event.account_id.value_or(custody::NO_ACCOUNT);
                accounts[account].cash += event.amount.value_or(0);
                holdings[account][event.symbol.value_or("")] -= event.shares.value_or(0);
                break;
            }
            case SeasonEventType::MatchResult:
            case SeasonEventType::GameweekBoundary:
            // Purely informational annotations, no ledger mutation of
            // their own -- a ForcedLiquidation's actual fill is already a
            // separate Trade event (buyer/seller identified there); MarginCall
            // and Insolvency never move cash or shares by themselves.
            case SeasonEventType::MarginCall:
            case SeasonEventType::ForcedLiquidation:
            case SeasonEventType::Insolvency:
                break;
        }
    }

    void drop_zero_holdings() {
        for (auto account_it = holdings.begin(); account_it != holdings.end();) {
            auto& by_symbol = account_it->second;
            for (auto it = by_symbol.begin(); it != by_symbol.end();) {
                it = it->second == 0 ? by_symbol.erase(it) : std::next(it);
            }
            account_it = by_symbol.empty() ? holdings.erase(account_it) : std::next(account_it);
        }
    }
};

LedgerState replay_ledger(const SeasonRecording& recording, std::uint64_t up_to_sequence) {
    LedgerState state;
    recording.visit_up_to(up_to_sequence, [&state](const SeasonEvent& event) { state.apply(event); });
    state.drop_zero_holdings();
    return state;
}

}  // namespace

std::vector<LeaderboardRow> compute_leaderboard(const SeasonRecording& recording,
                                                std::uint64_t up_to_sequence) {
    const LedgerState state = replay_ledger(recording, up_to_sequence);

    std::vector<LeaderboardRow> rows;
    rows.reserve(state.accounts.size());
    for (const auto& [id, account] : state.accounts) {
        if (account.is_house) continue;  // the production leaderboard excludes the house
        LeaderboardRow row;
        row.account_id = id;
        row.name = account.name;
        row.cash = account.cash;
        const auto holdings_it = state.holdings.find(id);
        if (holdings_it != state.holdings.end()) {
            for (const auto& [symbol, qty] : holdings_it->second) {
                const auto price_it = state.last_price.find(symbol);
                const exchange::Price price = price_it != state.last_price.end() ? price_it->second : 0;
                row.holdings_value += custody::notional_cents(price, qty);
            }
        }
        row.net_worth = row.cash + row.holdings_value;
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(), [](const LeaderboardRow& a, const LeaderboardRow& b) {
        if (a.net_worth != b.net_worth) return a.net_worth > b.net_worth;
        if (a.name != b.name) return a.name < b.name;
        return a.account_id < b.account_id;
    });
    return rows;
}

HoldingsMatrix compute_holdings(const SeasonRecording& recording, std::uint64_t up_to_sequence) {
    return replay_ledger(recording, up_to_sequence).holdings;
}

std::map<custody::AccountId, custody::Cents> compute_cash(const SeasonRecording& recording,
                                                          std::uint64_t up_to_sequence) {
    const LedgerState state = replay_ledger(recording, up_to_sequence);
    std::map<custody::AccountId, custody::Cents> cash;
    for (const auto& [id, account] : state.accounts) cash[id] = account.cash;
    return cash;
}

custody::Cents compute_pool_balance(const SeasonRecording& recording, std::uint64_t up_to_sequence) {
    return replay_ledger(recording, up_to_sequence).pool;
}

std::vector<PoolPoint> pool_history(const SeasonRecording& recording, std::uint64_t up_to_sequence) {
    // The pool balance snapshotted at each settled gameweek -- the pool-over-time
    // panel's data. Read straight off the GameweekBoundary events, so
    // it needs no replay and is trivially the same number the real ledger held.
    std::vector<PoolPoint> points;
    recording.visit_up_to(up_to_sequence, [&points](const SeasonEvent& event) {
        if (event.type == SeasonEventType::GameweekBoundary) {
            points.push_back(PoolPoint{event.gameweek.value_or(0), event.sequence,
                                       event.pool_balance.value_or(0)});
        }
    });
    return points;
}

std::vector<PricePoint> compute_price_history(const SeasonRecording& recording,
                                              const custody::Symbol& symbol,
                                              std::uint64_t up_to_sequence) {
    std::vector<PricePoint> points;
    recording.visit_up_to(up_to_sequence, [&](const SeasonEvent& event) {
        if (event.symbol != symbol) return;
        if (event.type == SeasonEventType::Listing) {
            points.push_back(PricePoint{event.sequence, event.ts, event.opening_price.value_or(0)});
        } else if (event.type == SeasonEventType::Trade) {
            points.push_back(PricePoint{event.sequence, event.ts, event.trade_price.value_or(0)});
        }
    });
    return points;
}

std::vector<SeasonEvent> trade_tape(const SeasonRecording& recording, std::uint64_t up_to_sequence,
                                    std::size_t last_n) {
    std::vector<SeasonEvent> trades;
    recording.visit_up_to(up_to_sequence, [&trades](const SeasonEvent& event) {
        if (event.type == SeasonEventType::Trade) trades.push_back(event);
    });
    if (trades.size() > last_n) {
        trades.erase(trades.begin(),
                     trades.begin() + static_cast<std::ptrdiff_t>(trades.size() - last_n));
    }
    return trades;
}

std::vector<GameweekMarker> gameweek_boundaries(const SeasonRecording& recording,
                                                std::uint64_t up_to_sequence) {
    std::vector<GameweekMarker> markers;
    recording.visit_up_to(up_to_sequence, [&markers](const SeasonEvent& event) {
        if (event.type == SeasonEventType::GameweekBoundary) {
            markers.push_back(GameweekMarker{event.gameweek.value_or(0), event.sequence});
        }
    });
    return markers;
}

}  // namespace exchange::observer
