#pragma once

#include <string>

#include <nlohmann/json.hpp>

// The seam between the Phase 13 HTTP transport and the game. HttpServer is
// pure transport: it parses requests, extracts the bearer token, and hands
// everything to this interface -- it knows nothing about auth rules, seasons,
// or money (the same dependency-inversion shape as BrokerageContext). The
// play service (auth + GameweekController) implements it; season_play wires
// the two together, so server_web never depends on sim code.
namespace exchange::server::web {

struct ApiResponse {
    int status = 200;           // HTTP status the transport should send
    nlohmann::json body;        // serialized as application/json
};

class PlayApi {
public:
    virtual ~PlayApi() = default;

    virtual ApiResponse register_user(const nlohmann::json& body) = 0;
    virtual ApiResponse login(const nlohmann::json& body) = 0;
    // `token` is the raw bearer token from the Authorization header ("" if
    // absent) -- authentication decisions belong to the implementation.
    virtual ApiResponse state(const std::string& token) = 0;
    virtual ApiResponse submit_order(const std::string& token, const nlohmann::json& body) = 0;
    virtual ApiResponse cancel_order(const std::string& token, const nlohmann::json& body) = 0;
    virtual ApiResponse advance(const std::string& token) = 0;
};

}  // namespace exchange::server::web
