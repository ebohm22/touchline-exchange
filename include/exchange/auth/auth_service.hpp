#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

// Phase 13's bare-minimum self-hosted auth: username/password registration
// and login, in-memory session tokens. "Bare minimum" governs SCOPE (no
// email, no OAuth, no reset flow), not correctness -- a password is only ever
// stored as an Argon2id encoded hash, never recoverable. State is
// deliberately in-memory (plan 2.6): auth credentials are the one thing NOT
// reconstructable from the Phase 8 event log, and get their own small
// persistence when durability lands.
//
// No Asio, no Boost, no custody dependency -- pure enough for unit_tests.
// Account ids are plain integers here; binding them to custody accounts is
// the play service's job.
namespace exchange::auth {

struct AuthResult {
    bool ok = false;
    std::string error;  // "username_taken" | "invalid_credentials" | "invalid_input"
    std::string token;  // a fresh session token when ok
};

class AuthService {
public:
    AuthService() = default;

    // Hashes the password (Argon2id, random salt) and creates the user. A
    // successful registration also opens a session (the returned token), so
    // the UI needs no second round trip.
    AuthResult register_user(const std::string& username, const std::string& password);

    // Verifies the password against the stored hash; issues a fresh session
    // token on success. The error is the same for unknown-user and
    // wrong-password, so login can't be used to probe usernames.
    AuthResult login(const std::string& username, const std::string& password);

    // Attach the exchange account minted for this user (called once by the
    // play service right after registration).
    void bind_account(const std::string& username, std::uint64_t account_id);

    // Undo a registration whose exchange-account creation failed, so the
    // username isn't left claimed with no account behind it.
    void remove_user(const std::string& username);

    // Session token -> bound account id. nullopt for an unknown token or a
    // user with no bound account.
    std::optional<std::uint64_t> account_for_token(const std::string& token) const;
    std::optional<std::string> username_for_token(const std::string& token) const;

    // Test seam: the stored credential for a user ("" if unknown). Lets tests
    // assert the plaintext password never touches storage.
    std::string stored_hash(const std::string& username) const;

private:
    struct User {
        std::string password_hash;  // Argon2id encoded string, never plaintext
        std::uint64_t account_id = 0;
    };

    std::string issue_token_locked(const std::string& username);

    mutable std::mutex mutex_;
    std::map<std::string, User> users_;          // username -> credential/account
    std::map<std::string, std::string> sessions_;  // token -> username
};

}  // namespace exchange::auth
