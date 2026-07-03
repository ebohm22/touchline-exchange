#include "exchange/custody/sqlite_store.hpp"

#include <sqlite3.h>

#include <stdexcept>
#include <string>

namespace exchange::custody {

namespace {

// A prepared statement that binds args, runs to completion, and finalizes --
// used for the write path (INSERT/UPSERT). Throws on any SQLite error, since a
// persistence failure is a hard fault, not a per-order bad-input case.
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) : db_(db) {
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt_, nullptr) != SQLITE_OK) {
            throw std::runtime_error(std::string("sqlite prepare failed: ") + sqlite3_errmsg(db_));
        }
    }
    ~Stmt() { sqlite3_finalize(stmt_); }

    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    void bind_int(int i, sqlite3_int64 v) { sqlite3_bind_int64(stmt_, i, v); }
    void bind_text(int i, const std::string& v) {
        sqlite3_bind_text(stmt_, i, v.c_str(), -1, SQLITE_TRANSIENT);
    }

    // Steps once; returns true if a row is available (SELECT), false when done.
    bool step_row() {
        int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error(std::string("sqlite step failed: ") + sqlite3_errmsg(db_));
    }
    void run() {  // for writes: expect DONE
        if (sqlite3_step(stmt_) != SQLITE_DONE) {
            throw std::runtime_error(std::string("sqlite write failed: ") + sqlite3_errmsg(db_));
        }
    }

    sqlite3_int64 col_int(int i) { return sqlite3_column_int64(stmt_, i); }
    std::string col_text(int i) {
        const unsigned char* p = sqlite3_column_text(stmt_, i);
        return p ? reinterpret_cast<const char*>(p) : std::string{};
    }

private:
    sqlite3* db_;
    sqlite3_stmt* stmt_ = nullptr;
};

sqlite3_int64 as_i64(std::uint64_t v) { return static_cast<sqlite3_int64>(v); }

}  // namespace

SqliteStore::SqliteStore(const std::string& path) {
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "unknown";
        sqlite3_close(db_);
        db_ = nullptr;
        throw std::runtime_error("sqlite open failed: " + msg);
    }
    exec("PRAGMA journal_mode=WAL;");
    exec("PRAGMA synchronous=NORMAL;");
    exec("PRAGMA foreign_keys=OFF;");
    exec("CREATE TABLE IF NOT EXISTS accounts ("
         "id INTEGER PRIMARY KEY, broker_name TEXT NOT NULL, "
         "starting_cash INTEGER NOT NULL, token_hash TEXT NOT NULL);");
    exec("CREATE TABLE IF NOT EXISTS cash (account INTEGER PRIMARY KEY, cents INTEGER NOT NULL);");
    exec("CREATE TABLE IF NOT EXISTS positions ("
         "account INTEGER NOT NULL, symbol TEXT NOT NULL, shares INTEGER NOT NULL, "
         "PRIMARY KEY(account, symbol));");
    exec("CREATE TABLE IF NOT EXISTS issuance (symbol TEXT PRIMARY KEY, total INTEGER NOT NULL);");
    exec("CREATE TABLE IF NOT EXISTS processed_fills ("
         "symbol TEXT NOT NULL, fill_seq INTEGER NOT NULL, side INTEGER NOT NULL, "
         "PRIMARY KEY(symbol, fill_seq, side));");
    exec("CREATE TABLE IF NOT EXISTS position_snapshots ("
         "gameweek INTEGER NOT NULL, account INTEGER NOT NULL, symbol TEXT NOT NULL, qty INTEGER NOT NULL, "
         "PRIMARY KEY(gameweek, account, symbol));");
    exec("CREATE TABLE IF NOT EXISTS paid_gameweeks (gameweek INTEGER PRIMARY KEY);");
    // A tiny key/value table for singleton system state -- currently just the
    // dividend-pool balance, kept write-through like cash so the closed
    // economy survives a restart.
    exec("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value INTEGER NOT NULL);");
}

SqliteStore::~SqliteStore() { sqlite3_close(db_); }

void SqliteStore::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown";
        sqlite3_free(err);
        throw std::runtime_error("sqlite exec failed: " + msg);
    }
}

void SqliteStore::upsert_account(const Account& account, const std::string& token_hash) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_,
           "INSERT INTO accounts(id, broker_name, starting_cash, token_hash) VALUES(?,?,?,?) "
           "ON CONFLICT(id) DO UPDATE SET broker_name=excluded.broker_name, "
           "starting_cash=excluded.starting_cash, token_hash=excluded.token_hash;");
    s.bind_int(1, as_i64(account.id));
    s.bind_text(2, account.broker_name);
    s.bind_int(3, account.starting_cash);
    s.bind_text(4, token_hash);
    s.run();
}

std::vector<StoredAccount> SqliteStore::load_accounts() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<StoredAccount> out;
    Stmt s(db_, "SELECT id, broker_name, starting_cash, token_hash FROM accounts;");
    while (s.step_row()) {
        Account a{static_cast<AccountId>(s.col_int(0)), s.col_text(1), s.col_int(2)};
        out.push_back(StoredAccount{a, s.col_text(3)});
    }
    return out;
}

void SqliteStore::set_cash(AccountId account, Cents cents) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "INSERT INTO cash(account, cents) VALUES(?,?) "
                "ON CONFLICT(account) DO UPDATE SET cents=excluded.cents;");
    s.bind_int(1, as_i64(account));
    s.bind_int(2, cents);
    s.run();
}

void SqliteStore::set_position(AccountId account, const Symbol& symbol, Shares shares) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "INSERT INTO positions(account, symbol, shares) VALUES(?,?,?) "
                "ON CONFLICT(account, symbol) DO UPDATE SET shares=excluded.shares;");
    s.bind_int(1, as_i64(account));
    s.bind_text(2, symbol);
    s.bind_int(3, shares);
    s.run();
}

void SqliteStore::set_issuance(const Symbol& symbol, Shares total) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "INSERT INTO issuance(symbol, total) VALUES(?,?) "
                "ON CONFLICT(symbol) DO UPDATE SET total=excluded.total;");
    s.bind_text(1, symbol);
    s.bind_int(2, total);
    s.run();
}

void SqliteStore::record_processed_fill(const Symbol& symbol, std::uint64_t fill_seq, exchange::Side side) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "INSERT OR IGNORE INTO processed_fills(symbol, fill_seq, side) VALUES(?,?,?);");
    s.bind_text(1, symbol);
    s.bind_int(2, as_i64(fill_seq));
    s.bind_int(3, side == exchange::Side::Sell ? 1 : 0);
    s.run();
}

std::unordered_map<AccountId, Cents> SqliteStore::load_cash() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::unordered_map<AccountId, Cents> out;
    Stmt s(db_, "SELECT account, cents FROM cash;");
    while (s.step_row()) out[static_cast<AccountId>(s.col_int(0))] = s.col_int(1);
    return out;
}

std::vector<Position> SqliteStore::load_positions() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Position> out;
    Stmt s(db_, "SELECT account, symbol, shares FROM positions;");
    while (s.step_row()) {
        out.push_back(Position{static_cast<AccountId>(s.col_int(0)), s.col_text(1), s.col_int(2)});
    }
    return out;
}

std::unordered_map<Symbol, Shares> SqliteStore::load_issuance() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::unordered_map<Symbol, Shares> out;
    Stmt s(db_, "SELECT symbol, total FROM issuance;");
    while (s.step_row()) out[s.col_text(0)] = s.col_int(1);
    return out;
}

std::vector<ProcessedFill> SqliteStore::load_processed_fills() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ProcessedFill> out;
    Stmt s(db_, "SELECT symbol, fill_seq, side FROM processed_fills;");
    while (s.step_row()) {
        auto side = s.col_int(2) == 1 ? exchange::Side::Sell : exchange::Side::Buy;
        out.push_back(ProcessedFill{s.col_text(0), static_cast<std::uint64_t>(s.col_int(1)), side});
    }
    return out;
}

void SqliteStore::add_snapshot_row(const PositionSnapshot& row) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "INSERT INTO position_snapshots(gameweek, account, symbol, qty) VALUES(?,?,?,?) "
                "ON CONFLICT(gameweek, account, symbol) DO UPDATE SET qty=excluded.qty;");
    s.bind_int(1, as_i64(row.gameweek));
    s.bind_int(2, as_i64(row.account));
    s.bind_text(3, row.symbol);
    s.bind_int(4, row.qty);
    s.run();
}

std::vector<PositionSnapshot> SqliteStore::load_snapshots() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PositionSnapshot> out;
    Stmt s(db_, "SELECT gameweek, account, symbol, qty FROM position_snapshots;");
    while (s.step_row()) {
        out.push_back(PositionSnapshot{static_cast<std::uint32_t>(s.col_int(0)),
                                       static_cast<AccountId>(s.col_int(1)), s.col_text(2), s.col_int(3)});
    }
    return out;
}

void SqliteStore::mark_gameweek_paid(std::uint32_t gameweek) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "INSERT OR IGNORE INTO paid_gameweeks(gameweek) VALUES(?);");
    s.bind_int(1, as_i64(gameweek));
    s.run();
}

std::vector<std::uint32_t> SqliteStore::load_paid_gameweeks() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::uint32_t> out;
    Stmt s(db_, "SELECT gameweek FROM paid_gameweeks;");
    while (s.step_row()) out.push_back(static_cast<std::uint32_t>(s.col_int(0)));
    return out;
}

void SqliteStore::set_pool_balance(Cents cents) {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "INSERT INTO meta(key, value) VALUES('pool_balance', ?) "
                "ON CONFLICT(key) DO UPDATE SET value=excluded.value;");
    s.bind_int(1, cents);
    s.run();
}

Cents SqliteStore::load_pool_balance() {
    std::lock_guard<std::mutex> lock(mutex_);
    Stmt s(db_, "SELECT value FROM meta WHERE key='pool_balance';");
    return s.step_row() ? s.col_int(0) : 0;
}

}  // namespace exchange::custody
