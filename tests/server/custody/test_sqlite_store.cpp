// SqliteStore specification: durable custody state that survives a restart. The
// key Phase 6 property -- accounts, cash, positions, issuance, and the
// processed-fill dedupe set reload exactly, so a restarted ledger is identical
// and replayed fills are no-ops.

#include <filesystem>
#include <random>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/sqlite_store.hpp"
#include "exchange/custody/types.hpp"

using namespace exchange;
using namespace exchange::custody;

namespace {

// A process-unique temp DB path (ctest may run test cases in parallel), cleaned
// up so each run starts fresh.
class TempDb {
public:
    TempDb() {
        std::random_device rd;
        auto name = "mx_custody_" + std::to_string(rd()) + "_" + std::to_string(rd()) + ".db";
        path_ = (std::filesystem::temp_directory_path() / name).string();
        remove_all();
    }
    ~TempDb() { remove_all(); }
    const std::string& path() const { return path_; }

private:
    void remove_all() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        std::filesystem::remove(path_ + "-wal", ec);
        std::filesystem::remove(path_ + "-shm", ec);
    }
    std::string path_;
};

AccountFill buy(AccountId a, const Symbol& s, Price p, Qty q, std::uint64_t seq) {
    return AccountFill{a, s, Side::Buy, p, q, 0, seq};
}
AccountFill sell(AccountId a, const Symbol& s, Price p, Qty q, std::uint64_t seq) {
    return AccountFill{a, s, Side::Sell, p, q, 0, seq};
}

}  // namespace

TEST_CASE("01 accounts persist and reload with their token hash", "[sqlite-store]") {
    TempDb db;
    AccountId id = 0;
    std::string token;
    {
        SqliteStore store(db.path());
        CustodyLedger ledger(store);
        AccountRegistry registry(store, ledger, 1'000'000);
        auto r = registry.signup("alice");
        id = r.account.id;
        token = r.token;
    }
    {
        SqliteStore store(db.path());
        CustodyLedger ledger(store);
        AccountRegistry registry(store, ledger, 1'000'000);
        auto found = registry.lookup(id);
        REQUIRE(found.has_value());
        REQUIRE(found->broker_name == "alice");
        REQUIRE(registry.authenticate(id, token));
    }
}

TEST_CASE("02 cash, positions and issuance persist and reload", "[sqlite-store]") {
    TempDb db;
    {
        SqliteStore store(db.path());
        CustodyLedger ledger(store);
        ledger.open_account(2, 1'000'000);
        ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 100);
        ledger.apply_account_fill(sell(HOUSE_ACCOUNT, "ARS", 500, 30, 1));
        ledger.apply_account_fill(buy(2, "ARS", 500, 30, 1));
    }
    {
        SqliteStore store(db.path());
        CustodyLedger ledger(store);
        REQUIRE(ledger.cash(2) == 985'000);
        REQUIRE(ledger.position(2, "ARS") == 30);
        REQUIRE(ledger.position(HOUSE_ACCOUNT, "ARS") == 70);
        REQUIRE(ledger.integrity_check("ARS").balanced);
    }
}

TEST_CASE("03 the processed-fill dedupe set survives a restart", "[sqlite-store]") {
    TempDb db;
    {
        SqliteStore store(db.path());
        CustodyLedger ledger(store);
        ledger.open_account(2, 1'000'000);
        ledger.apply_account_fill(buy(2, "ARS", 500, 10, 42));
    }
    {
        SqliteStore store(db.path());
        CustodyLedger ledger(store);
        REQUIRE(ledger.cash(2) == 995'000);
        // Replaying a fill processed before the restart must be a no-op.
        ledger.apply_account_fill(buy(2, "ARS", 500, 10, 42));
        REQUIRE(ledger.cash(2) == 995'000);
        REQUIRE(ledger.position(2, "ARS") == 10);
    }
}
