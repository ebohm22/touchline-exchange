#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

namespace exchange::custody {

// An account row as persisted (identity + the auth token hash the registry
// checks at authenticate()). The plaintext token is shown to the broker once at
// signup and never stored.
struct StoredAccount {
    Account     account;
    std::string token_hash;
};

// One applied-fill dedupe key. fill_seq is only unique WITHIN a symbol's engine,
// so the symbol is part of the key -- (symbol, fill_seq, side) is globally unique
// (each match yields one buy and one sell for a symbol's sequence).
struct ProcessedFill {
    Symbol         symbol;
    std::uint64_t  fill_seq;
    exchange::Side side;
};

// Durable backing for the account/custody state. The in-memory ledger + registry
// stay the hot read path; every mutation ALSO writes through here so state
// survives a restart. Implementations are current-state (upsert) rather than an
// event log, so load_* rebuilds directly.
//
// All methods may be called from multiple threads (the ledger's writer threads,
// the registry, the scheduler): implementations must be internally synchronized.
class PersistentStore {
public:
    virtual ~PersistentStore() = default;

    // --- accounts (AccountRegistry) ---
    virtual void upsert_account(const Account& account, const std::string& token_hash) = 0;
    virtual std::vector<StoredAccount> load_accounts() = 0;

    // --- cash / positions / issuance (CustodyLedger) ---
    virtual void set_cash(AccountId account, Cents cents) = 0;
    virtual void set_position(AccountId account, const Symbol& symbol, Shares shares) = 0;
    virtual void set_issuance(const Symbol& symbol, Shares total) = 0;
    virtual void record_processed_fill(const Symbol& symbol, std::uint64_t fill_seq, exchange::Side side) = 0;

    virtual std::unordered_map<AccountId, Cents> load_cash() = 0;
    virtual std::vector<Position> load_positions() = 0;
    virtual std::unordered_map<Symbol, Shares> load_issuance() = 0;
    virtual std::vector<ProcessedFill> load_processed_fills() = 0;

    // --- dividends (DividendEngine) ---
    virtual void add_snapshot_row(const PositionSnapshot& row) = 0;
    virtual std::vector<PositionSnapshot> load_snapshots() = 0;
    virtual void mark_gameweek_paid(std::uint32_t gameweek) = 0;
    virtual std::vector<std::uint32_t> load_paid_gameweeks() = 0;

    // --- dividend pool ---
    // The single system-level pool balance, write-through like cash so the
    // closed economy survives a restart. load returns 0 for a fresh store.
    virtual void set_pool_balance(Cents cents) = 0;
    virtual Cents load_pool_balance() = 0;
};

// A no-op store: nothing is persisted, every load returns empty. The default for
// unit tests that only care about in-memory ledger behavior, and for running the
// server in a throwaway/ephemeral mode.
class NullStore : public PersistentStore {
public:
    void upsert_account(const Account&, const std::string&) override {}
    std::vector<StoredAccount> load_accounts() override { return {}; }

    void set_cash(AccountId, Cents) override {}
    void set_position(AccountId, const Symbol&, Shares) override {}
    void set_issuance(const Symbol&, Shares) override {}
    void record_processed_fill(const Symbol&, std::uint64_t, exchange::Side) override {}

    std::unordered_map<AccountId, Cents> load_cash() override { return {}; }
    std::vector<Position> load_positions() override { return {}; }
    std::unordered_map<Symbol, Shares> load_issuance() override { return {}; }
    std::vector<ProcessedFill> load_processed_fills() override { return {}; }

    void add_snapshot_row(const PositionSnapshot&) override {}
    std::vector<PositionSnapshot> load_snapshots() override { return {}; }
    void mark_gameweek_paid(std::uint32_t) override {}
    std::vector<std::uint32_t> load_paid_gameweeks() override { return {}; }

    void set_pool_balance(Cents) override {}
    Cents load_pool_balance() override { return 0; }
};

}  // namespace exchange::custody
