#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/types.hpp"

namespace exchange::custody {

// Returned once at signup. The plaintext token is the broker's credential for
// reconnecting (authenticate); only its hash is ever stored, so it is shown here
// and never again.
struct SignupResult {
    Account     account;
    std::string token;
};

// Mints broker accounts and holds their identity + auth-token hash. Funding the
// account's starting cash is delegated to the CustodyLedger (which owns money),
// so signup is "create identity, then fund" -- and a restart reloads identities
// from the store while the ledger reloads the (already-funded) cash, never
// double-crediting.
//
// The house (HOUSE_ACCOUNT) is deliberately NOT a registry account.
class AccountRegistry {
public:
    // starting_cash_schedule: an optional
    // per-signup starting-cash sequence, consumed in signup order -- signup N
    // (0-based, counting only signups made through this object) is funded
    // schedule[N] if present, else the uniform starting_cash. Empty (the
    // default) == every broker gets the uniform amount, exactly as before. The
    // season harness fills it with seeded log-normal draws in bot order; nothing
    // else uses it.
    AccountRegistry(PersistentStore& store, CustodyLedger& ledger, Cents starting_cash,
                    std::vector<Cents> starting_cash_schedule = {});

    SignupResult signup(const std::string& broker_name);
    // Explicit-amount signup: the human-onboarding path. Funds
    // exactly `starting_cash`, bypassing (and not consuming a slot of) the
    // schedule. Callable only from the trusted application layer -- the wire
    // protocol has no way to express an amount, so no client can mint cash.
    SignupResult signup(const std::string& broker_name, Cents starting_cash);
    std::optional<Account> lookup(AccountId id) const;
    bool authenticate(AccountId id, const std::string& token) const;
    std::vector<Account> all_accounts() const;  // brokers only; house excluded

private:
    PersistentStore& store_;
    CustodyLedger&   ledger_;
    Cents            starting_cash_;
    std::vector<Cents> starting_cash_schedule_;

    SignupResult create_account(const std::string& broker_name, std::optional<Cents> explicit_cash);

    mutable std::mutex mutex_;
    AccountId          next_id_;  // last-assigned id; broker ids start above HOUSE_ACCOUNT
    std::size_t        signups_ = 0;  // signups made through this object (schedule index)
    std::unordered_map<AccountId, StoredAccount> accounts_;
};

}  // namespace exchange::custody
