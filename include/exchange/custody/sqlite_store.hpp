#pragma once

#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/types.hpp"

// Opaque -- <sqlite3.h> is included only in the .cpp so it never leaks into the
// rest of the build.
struct sqlite3;

namespace exchange::custody {

// A durable PersistentStore backed by an embedded SQLite database (current-state
// upsert tables, not an event log). One connection, guarded by an internal mutex
// so every caller -- the ledger's writer threads, the registry, the scheduler --
// serializes on it; that also sidesteps SQLite's own cross-thread rules. Opened
// with WAL + synchronous=NORMAL for crash-safe, low-overhead writes.
//
// Pass ":memory:" for an ephemeral DB (note: a fresh :memory: DB per open, so it
// does NOT survive reopening -- restart tests use a real file path).
class SqliteStore : public PersistentStore {
public:
    explicit SqliteStore(const std::string& path);
    ~SqliteStore() override;

    SqliteStore(const SqliteStore&) = delete;
    SqliteStore& operator=(const SqliteStore&) = delete;

    void upsert_account(const Account& account, const std::string& token_hash) override;
    std::vector<StoredAccount> load_accounts() override;

    void set_cash(AccountId account, Cents cents) override;
    void set_position(AccountId account, const Symbol& symbol, Shares shares) override;
    void set_issuance(const Symbol& symbol, Shares total) override;
    void record_processed_fill(const Symbol& symbol, std::uint64_t fill_seq, exchange::Side side) override;

    std::unordered_map<AccountId, Cents> load_cash() override;
    std::vector<Position> load_positions() override;
    std::unordered_map<Symbol, Shares> load_issuance() override;
    std::vector<ProcessedFill> load_processed_fills() override;

    void add_snapshot_row(const PositionSnapshot& row) override;
    std::vector<PositionSnapshot> load_snapshots() override;
    void mark_gameweek_paid(std::uint32_t gameweek) override;
    std::vector<std::uint32_t> load_paid_gameweeks() override;

    void set_pool_balance(Cents cents) override;
    Cents load_pool_balance() override;

private:
    void exec(const char* sql);  // run a statement with no bindings/results

    mutable std::mutex mutex_;
    sqlite3* db_ = nullptr;
};

}  // namespace exchange::custody
