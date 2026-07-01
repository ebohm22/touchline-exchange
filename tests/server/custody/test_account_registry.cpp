// AccountRegistry specification: minting broker identities, funding their
// starting cash via the ledger, and authenticating a reconnecting broker by the
// one-time token issued at signup.

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/account_registry.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/types.hpp"

using namespace exchange::custody;

namespace {
constexpr Cents kStart = 1'000'000;
}

TEST_CASE("01 signup mints an account with the configured starting cash", "[account-registry]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);

    SignupResult r = registry.signup("alice");

    REQUIRE(r.account.broker_name == "alice");
    REQUIRE(r.account.starting_cash == kStart);
    REQUIRE(r.account.id != NO_ACCOUNT);
    REQUIRE(r.account.id != HOUSE_ACCOUNT);
    REQUIRE_FALSE(r.token.empty());
}

TEST_CASE("02 signup funds the ledger with the starting cash", "[account-registry]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);

    SignupResult r = registry.signup("alice");

    REQUIRE(ledger.cash(r.account.id) == kStart);
}

TEST_CASE("03 authenticate accepts the right token and rejects a wrong one", "[account-registry]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);
    SignupResult r = registry.signup("alice");

    REQUIRE(registry.authenticate(r.account.id, r.token));
    REQUIRE_FALSE(registry.authenticate(r.account.id, "not-the-token"));
    REQUIRE_FALSE(registry.authenticate(9999, r.token));  // unknown account
}

TEST_CASE("04 lookup returns the account, or nullopt for an unknown id", "[account-registry]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);
    SignupResult r = registry.signup("alice");

    auto found = registry.lookup(r.account.id);
    REQUIRE(found.has_value());
    REQUIRE(found->broker_name == "alice");
    REQUIRE_FALSE(registry.lookup(9999).has_value());
}

TEST_CASE("05 broker ids are distinct and above the reserved house id", "[account-registry]") {
    NullStore store;
    CustodyLedger ledger(store);
    AccountRegistry registry(store, ledger, kStart);

    auto a = registry.signup("alice");
    auto b = registry.signup("bob");

    REQUIRE(a.account.id != b.account.id);
    REQUIRE(a.account.id > HOUSE_ACCOUNT);
    REQUIRE(b.account.id > HOUSE_ACCOUNT);
}
