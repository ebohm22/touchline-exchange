#pragma once

#include <optional>
#include <string>

#include "exchange/auth/auth_service.hpp"
#include "exchange/server/web/play_api.hpp"
#include "exchange/sim/gameweek_controller.hpp"

// The glue between the HTTP transport and the game: implements server_web's
// PlayApi by composing AuthService (who are you) with GameweekController
// (what may you do). This is the ONLY component that sees both sides, so
// server_web stays sim-free and auth_core stays transport-free.
//
// Registration is two-phase -- claim the username (auth), then mint the
// funded exchange account (controller) -- and rolls the claim back if the
// second step fails, so a username is never left dangling without an account.
namespace exchange::sim {

class PlayService : public server::web::PlayApi {
public:
    PlayService(GameweekController& controller, auth::AuthService& auth);

    server::web::ApiResponse register_user(const nlohmann::json& body) override;
    server::web::ApiResponse login(const nlohmann::json& body) override;
    server::web::ApiResponse state(const std::string& token) override;
    server::web::ApiResponse submit_order(const std::string& token,
                                          const nlohmann::json& body) override;
    server::web::ApiResponse cancel_order(const std::string& token,
                                          const nlohmann::json& body) override;
    server::web::ApiResponse advance(const std::string& token) override;

private:
    std::optional<custody::AccountId> authenticated(const std::string& token) const;

    GameweekController& controller_;
    auth::AuthService& auth_;
};

}  // namespace exchange::sim
