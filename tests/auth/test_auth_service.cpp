// Phase 13 auth layer (plan 2.2/3.4): bare-minimum scope, correct where it
// counts -- a password is never stored recoverably, login answers correctly,
// and session tokens map back to bound accounts.

#include <string>

#include <catch2/catch_test_macros.hpp>

#include "exchange/auth/auth_service.hpp"

using exchange::auth::AuthResult;
using exchange::auth::AuthService;

TEST_CASE("registering stores only a password hash, never the plaintext", "[auth]") {
    AuthService auth;
    const AuthResult result = auth.register_user("alice", "correct horse battery");
    REQUIRE(result.ok);
    REQUIRE_FALSE(result.token.empty());

    const std::string stored = auth.stored_hash("alice");
    REQUIRE_FALSE(stored.empty());
    // The stored credential is an Argon2id encoded string and contains no
    // trace of the plaintext.
    CHECK(stored.rfind("$argon2id$", 0) == 0);
    CHECK(stored.find("correct horse battery") == std::string::npos);
}

TEST_CASE("login accepts the right password and rejects the wrong one", "[auth]") {
    AuthService auth;
    REQUIRE(auth.register_user("alice", "opensesame").ok);

    const AuthResult good = auth.login("alice", "opensesame");
    REQUIRE(good.ok);
    REQUIRE_FALSE(good.token.empty());

    const AuthResult wrong = auth.login("alice", "opensesame!");
    CHECK_FALSE(wrong.ok);
    CHECK(wrong.error == "invalid_credentials");

    // Unknown user fails with the SAME error, so login can't probe usernames.
    const AuthResult unknown = auth.login("mallory", "opensesame");
    CHECK_FALSE(unknown.ok);
    CHECK(unknown.error == "invalid_credentials");
}

TEST_CASE("usernames are unique; removing a failed registration frees the name", "[auth]") {
    AuthService auth;
    REQUIRE(auth.register_user("alice", "password1").ok);

    const AuthResult duplicate = auth.register_user("alice", "password2");
    CHECK_FALSE(duplicate.ok);
    CHECK(duplicate.error == "username_taken");

    auth.remove_user("alice");
    CHECK(auth.register_user("alice", "password3").ok);
}

TEST_CASE("invalid input is rejected before any hashing happens", "[auth]") {
    AuthService auth;
    CHECK(auth.register_user("", "longenough").error == "invalid_input");
    CHECK(auth.register_user("alice", "abc").error == "invalid_input");  // too short
    CHECK(auth.register_user("a/b", "longenough").error == "invalid_input");
    CHECK(auth.register_user(std::string(33, 'a'), "longenough").error == "invalid_input");
}

TEST_CASE("session tokens resolve to the bound account, and only to it", "[auth]") {
    AuthService auth;
    const AuthResult registered = auth.register_user("alice", "opensesame");
    REQUIRE(registered.ok);

    // Before binding, the token identifies the user but no account.
    CHECK(auth.username_for_token(registered.token) == "alice");
    CHECK_FALSE(auth.account_for_token(registered.token).has_value());

    auth.bind_account("alice", 7);
    REQUIRE(auth.account_for_token(registered.token).has_value());
    CHECK(*auth.account_for_token(registered.token) == 7);

    // A second session (login) sees the same binding; garbage tokens see nothing.
    const AuthResult login = auth.login("alice", "opensesame");
    REQUIRE(login.ok);
    CHECK(login.token != registered.token);
    CHECK(*auth.account_for_token(login.token) == 7);
    CHECK_FALSE(auth.account_for_token("deadbeef").has_value());

    // Removing the user invalidates every outstanding session.
    auth.remove_user("alice");
    CHECK_FALSE(auth.account_for_token(registered.token).has_value());
    CHECK_FALSE(auth.username_for_token(login.token).has_value());
}
