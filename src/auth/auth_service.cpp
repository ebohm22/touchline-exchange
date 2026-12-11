#include "exchange/auth/auth_service.hpp"

#include <argon2.h>

#include <array>
#include <random>
#include <stdexcept>

namespace exchange::auth {

namespace {

// Argon2id parameters: interactive-login grade (a few tens of ms). The cost
// is a local-play tradeoff, not a security ceiling -- raise t/m before any
// public exposure. Changing them later is safe: the encoded hash records the
// parameters it was created with, and argon2id_verify honors them.
constexpr std::uint32_t kTimeCost = 2;
constexpr std::uint32_t kMemoryCostKib = 1u << 15;  // 32 MiB
constexpr std::uint32_t kParallelism = 1;
constexpr std::size_t kSaltLen = 16;
constexpr std::size_t kHashLen = 32;
constexpr std::size_t kEncodedLen = 128;

// Same shape as AccountRegistry's token generator: a random 128-bit value as
// 32 lowercase hex chars. std::random_device is fine for a play-money
// session credential (documented: not production authentication).
std::string random_hex_128() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<std::uint64_t> dist;
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (std::uint64_t half : {dist(rng), dist(rng)}) {
        for (int shift = 60; shift >= 0; shift -= 4) {
            out.push_back(kHex[(half >> shift) & 0xF]);
        }
    }
    return out;
}

std::string hash_password(const std::string& password) {
    std::array<std::uint8_t, kSaltLen> salt{};
    {
        std::random_device rd;
        std::uniform_int_distribution<unsigned> dist(0, 255);
        for (auto& byte : salt) byte = static_cast<std::uint8_t>(dist(rd));
    }
    std::array<char, kEncodedLen> encoded{};
    const int rc = argon2id_hash_encoded(kTimeCost, kMemoryCostKib, kParallelism, password.data(),
                                         password.size(), salt.data(), salt.size(), kHashLen,
                                         encoded.data(), encoded.size());
    if (rc != ARGON2_OK) {
        throw std::runtime_error(std::string("auth: argon2 hashing failed: ") +
                                 argon2_error_message(rc));
    }
    return std::string(encoded.data());
}

bool verify_password(const std::string& encoded, const std::string& password) {
    return argon2id_verify(encoded.c_str(), password.data(), password.size()) == ARGON2_OK;
}

bool valid_username(const std::string& username) {
    if (username.empty() || username.size() > 32) return false;
    for (char c : username) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-' || c == ' ';
        if (!ok) return false;
    }
    return username.front() != ' ' && username.back() != ' ';
}

}  // namespace

AuthResult AuthService::register_user(const std::string& username, const std::string& password) {
    AuthResult out;
    if (!valid_username(username) || password.size() < 4 || password.size() > 128) {
        out.error = "invalid_input";
        return out;
    }
    // Hash OUTSIDE the lock (it is deliberately slow); the emplace below
    // re-checks the claim atomically, so a racing duplicate still loses.
    const std::string hash = hash_password(password);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto [it, inserted] = users_.emplace(username, User{hash, 0});
    if (!inserted) {
        out.error = "username_taken";
        return out;
    }
    out.ok = true;
    out.token = issue_token_locked(username);
    return out;
}

AuthResult AuthService::login(const std::string& username, const std::string& password) {
    AuthResult out;
    std::string hash;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = users_.find(username);
        if (it != users_.end()) hash = it->second.password_hash;
    }
    // Verify outside the lock; a single indistinguishable failure for
    // unknown-user and wrong-password.
    if (hash.empty() || !verify_password(hash, password)) {
        out.error = "invalid_credentials";
        return out;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (users_.find(username) == users_.end()) {  // removed while verifying
        out.error = "invalid_credentials";
        return out;
    }
    out.ok = true;
    out.token = issue_token_locked(username);
    return out;
}

void AuthService::bind_account(const std::string& username, std::uint64_t account_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = users_.find(username);
    if (it != users_.end()) it->second.account_id = account_id;
}

void AuthService::remove_user(const std::string& username) {
    std::lock_guard<std::mutex> lock(mutex_);
    users_.erase(username);
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (it->second == username) {
            it = sessions_.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<std::uint64_t> AuthService::account_for_token(const std::string& token) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto session = sessions_.find(token);
    if (session == sessions_.end()) return std::nullopt;
    auto user = users_.find(session->second);
    if (user == users_.end() || user->second.account_id == 0) return std::nullopt;
    return user->second.account_id;
}

std::optional<std::string> AuthService::username_for_token(const std::string& token) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto session = sessions_.find(token);
    if (session == sessions_.end()) return std::nullopt;
    return session->second;
}

std::string AuthService::stored_hash(const std::string& username) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = users_.find(username);
    return it == users_.end() ? std::string() : it->second.password_hash;
}

std::string AuthService::issue_token_locked(const std::string& username) {
    std::string token = random_hex_128();
    sessions_.emplace(token, username);
    return token;
}

}  // namespace exchange::auth
