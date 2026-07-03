#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "exchange/observer/season_recording.hpp"

// Projections: every dashboard view is a PURE function of the
// recording up to a given sequence number. None of these store anything; call
// again with a different `up_to_sequence` and get a different, correct answer.
// That purity is the entire live/replay unification: "live" is just
// up_to_sequence == latest, "scrubbed to gameweek 12" is an earlier value,
// same code path.
//
// The money rules deliberately mirror the production custody layer, because
// the capstone test compares these projections against the REAL CustodyLedger
// mid-season:
//   - net worth = cash + Σ qty × last trade price (custody::NetWorth),
//   - the last-price oracle is seeded with each listing's opening price and
//     updated by every trade (LastTradeCache semantics),
//   - the house account is excluded from the leaderboard but IS a real holder
//     in the holdings matrix (SeasonController / DividendEngine semantics).
namespace exchange::observer {

struct LeaderboardRow {
    custody::AccountId account_id = custody::NO_ACCOUNT;
    std::string name;
    custody::Cents cash = 0;
    custody::Cents holdings_value = 0;
    custody::Cents net_worth = 0;

    friend bool operator==(const LeaderboardRow&, const LeaderboardRow&) = default;
};

// Net worth descending; ties broken by name then account id, so the order is
// deterministic (the production sort leaves tie order unspecified -- compare
// per-account values, not row order, when cross-checking).
std::vector<LeaderboardRow> compute_leaderboard(const SeasonRecording& recording,
                                                std::uint64_t up_to_sequence);

// account -> symbol -> shares, zero rows dropped. Includes the house.
using HoldingsMatrix = std::map<custody::AccountId, std::map<custody::Symbol, custody::Shares>>;
HoldingsMatrix compute_holdings(const SeasonRecording& recording, std::uint64_t up_to_sequence);

// Every account's cash, house included (the leaderboard excludes it).
std::map<custody::AccountId, custody::Cents> compute_cash(const SeasonRecording& recording,
                                                          std::uint64_t up_to_sequence);

// The DividendPool balance at T, replayed from fees + house diversion
// (in) and dividend movements (out), mirroring the real ledger. Only meaningful
// on a closed-economy recording; a an economy-off recording carries no fee/pool
// events and this stays 0 through trades (dividends would drive it negative,
// which is why the pool-over-time panel reads the snapshots below instead).
custody::Cents compute_pool_balance(const SeasonRecording& recording, std::uint64_t up_to_sequence);

struct PoolPoint {
    std::uint32_t gameweek = 0;
    std::uint64_t sequence = 0;
    custody::Cents balance = 0;

    friend bool operator==(const PoolPoint&, const PoolPoint&) = default;
};

// The pool balance snapshotted at each settled gameweek up to T. Read directly from the GameweekBoundary events.
std::vector<PoolPoint> pool_history(const SeasonRecording& recording, std::uint64_t up_to_sequence);

struct PricePoint {
    std::uint64_t sequence = 0;
    std::int64_t ts = 0;
    exchange::Price price = 0;

    friend bool operator==(const PricePoint&, const PricePoint&) = default;
};

// The symbol's opening price (its listing event) followed by every trade
// price, in sequence order. Empty if the symbol was never listed by T.
std::vector<PricePoint> compute_price_history(const SeasonRecording& recording,
                                              const custody::Symbol& symbol,
                                              std::uint64_t up_to_sequence);

// The most recent `last_n` trades at or before T, oldest first.
std::vector<SeasonEvent> trade_tape(const SeasonRecording& recording, std::uint64_t up_to_sequence,
                                    std::size_t last_n);

struct GameweekMarker {
    std::uint32_t gameweek = 0;
    std::uint64_t sequence = 0;  // the GameweekBoundary event's sequence

    friend bool operator==(const GameweekMarker&, const GameweekMarker&) = default;
};

// Every settled gameweek up to T -- the scrub bar's natural stops.
std::vector<GameweekMarker> gameweek_boundaries(const SeasonRecording& recording,
                                                std::uint64_t up_to_sequence);

}  // namespace exchange::observer
