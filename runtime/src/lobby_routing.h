#pragma once

#include <cstdint>
#include <cstring>

namespace nx::lobby::routing {

// Faster P2P liveness and fallback thresholds so restrictive NATs/routers
// that drop larger UDP gameplay packets fall back to Relay before the game disconnects.
constexpr int64_t kP2pPingIntervalMs = 1000;
constexpr int64_t kP2pDegradedMs = 1500;
constexpr int64_t kP2pExpireMs = 3000;

enum class Route {
    RelayOnly,
    DirectOnly,
    DirectWithRelayBackup,
};

inline Route decide_route(bool force_relay, bool peer_present, bool direct_ok, int64_t ms_since_last_pong) {
    if (force_relay || !peer_present || !direct_ok || ms_since_last_pong < 0 || ms_since_last_pong >= kP2pExpireMs) {
        return Route::RelayOnly;
    }
    if (ms_since_last_pong >= kP2pDegradedMs) {
        return Route::DirectWithRelayBackup;
    }
    return Route::DirectOnly;
}

inline bool env_truthy(const char* v) {
    if (!v || !*v) return false;
    return std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0 || std::strcmp(v, "TRUE") == 0 ||
           std::strcmp(v, "yes") == 0 || std::strcmp(v, "on") == 0;
}

}  // namespace nx::lobby::routing
