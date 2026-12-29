#include "lobby_routing.h"

#include <cassert>
#include <cstdio>

int main() {
    using nx::lobby::routing::Route;
    using nx::lobby::routing::decide_route;
    using nx::lobby::routing::env_truthy;
    using nx::lobby::routing::kP2pDegradedMs;
    using nx::lobby::routing::kP2pExpireMs;

    // Force relay always overrides direct P2P.
    assert(decide_route(true, true, true, 0) == Route::RelayOnly);
    assert(decide_route(true, true, true, 500) == Route::RelayOnly);
    assert(decide_route(true, true, true, 2000) == Route::RelayOnly);
    assert(decide_route(true, true, true, 5000) == Route::RelayOnly);

    // Missing peer, non-established direct link, or negative elapsed time.
    assert(decide_route(false, false, true, 0) == Route::RelayOnly);
    assert(decide_route(false, true, false, 0) == Route::RelayOnly);
    assert(decide_route(false, true, true, -1) == Route::RelayOnly);

    // Fresh P2P window [0, kP2pDegradedMs - 1].
    assert(decide_route(false, true, true, 0) == Route::DirectOnly);
    assert(decide_route(false, true, true, kP2pDegradedMs - 1) == Route::DirectOnly);

    // Degraded P2P window [kP2pDegradedMs, kP2pExpireMs - 1].
    assert(decide_route(false, true, true, kP2pDegradedMs) == Route::DirectWithRelayBackup);
    assert(decide_route(false, true, true, kP2pExpireMs - 1) == Route::DirectWithRelayBackup);

    // Expired P2P window [kP2pExpireMs, +inf).
    assert(decide_route(false, true, true, kP2pExpireMs) == Route::RelayOnly);
    assert(decide_route(false, true, true, kP2pExpireMs + 1000) == Route::RelayOnly);

    // env_truthy checks.
    assert(!env_truthy(nullptr));
    assert(!env_truthy(""));
    assert(!env_truthy("0"));
    assert(!env_truthy("false"));
    assert(env_truthy("1"));
    assert(env_truthy("true"));
    assert(env_truthy("TRUE"));
    assert(env_truthy("yes"));
    assert(env_truthy("on"));

    std::puts("lobby_routing_test: OK");
    return 0;
}
