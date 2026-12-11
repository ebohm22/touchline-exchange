#include "exchange/custody/account_registry.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>

namespace exchange::custody {

namespace {

// A random 128-bit token rendered as 32 lowercase hex chars. std::random_device
// is fine for a play-money credential (documented: not real authentication).
std::string generate_token() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<std::uint64_t> dist;
    const std::uint64_t hi = dist(rng);
    const std::uint64_t lo = dist(rng);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (std::uint64_t half : {hi, lo}) {
        for (int shift = 60; shift >= 0; shift -= 4) {
            out.push_back(kHex[(half >> shift) & 0xF]);
        }
    }
    return out;
}

// FNV-1a: a small, STABLE hash so a token stored before a restart still matches
// after it (std::hash is not guaranteed stable across runs/impls). Not
// cryptographic -- adequate for play money, flagged as forward-compat to harden.
std::string fnv1a_hex(const std::string& s) {
    std::uint64_t h = 1469598103934665603ull;
    for (char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ull;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(16);
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kHex[(h >> shift) & 0xF]);
    }
    return out;
}

}  // namespace

AccountRegistry::AccountRegistry(PersistentStore& store, CustodyLedger& ledger, Cents starting_cash,
                                 std::vector<Cents> starting_cash_schedule)
    : store_(store),
      ledger_(ledger),
      starting_cash_(starting_cash),
      starting_cash_schedule_(std::move(starting_cash_schedule)),
      next_id_(LIQUIDATOR_ACCOUNT) {
    for (auto& stored : store_.load_accounts()) {
        next_id_ = std::max(next_id_, stored.account.id);
        accounts_.emplace(stored.account.id, std::move(stored));
    }
}

SignupResult AccountRegistry::signup(const std::string& broker_name) {
    return create_account(broker_name, std::nullopt);
}

SignupResult AccountRegistry::signup(const std::string& broker_name, Cents starting_cash) {
    return create_account(broker_name, starting_cash);
}

SignupResult AccountRegistry::create_account(const std::string& broker_name,
                                             std::optional<Cents> explicit_cash) {
    Account account;
    std::string token = generate_token();
    Cents funding = explicit_cash.value_or(starting_cash_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // An explicit-amount signup neither reads nor consumes a schedule
        // slot, so an interleaved human never shifts a scheduled broker's draw.
        if (!explicit_cash) {
            if (signups_ < starting_cash_schedule_.size()) funding = starting_cash_schedule_[signups_];
            ++signups_;
        }
        account = Account{++next_id_, broker_name, funding};
        store_.upsert_account(account, fnv1a_hex(token));
        accounts_.emplace(account.id, StoredAccount{account, fnv1a_hex(token)});
    }
    // Fund the account outside the registry lock (ledger has its own mutex).
    ledger_.open_account(account.id, funding);
    return SignupResult{account, token};
}

std::optional<Account> AccountRegistry::lookup(AccountId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = accounts_.find(id);
    if (it == accounts_.end()) return std::nullopt;
    return it->second.account;
}

bool AccountRegistry::authenticate(AccountId id, const std::string& token) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = accounts_.find(id);
    if (it == accounts_.end()) return false;
    return it->second.token_hash == fnv1a_hex(token);
}

std::vector<Account> AccountRegistry::all_accounts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Account> out;
    out.reserve(accounts_.size());
    for (const auto& [id, stored] : accounts_) {
        (void)id;
        out.push_back(stored.account);
    }
    return out;
}

}  // namespace exchange::custody
