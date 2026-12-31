#include "recomp_achievements.h"
#include "recomp_achievements_logic.h"

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>

#include <nx/runtime.h>
#include <rl_achievements.h>

namespace nx::achievements {

namespace {

std::mutex g_mu;
AchievementTracker g_tracker;
bool g_initialized = false;
std::string g_last_presence;
std::chrono::steady_clock::time_point g_save_load_until{};

bool has_env(const char* name) {
    const char* v = std::getenv(name);
    return v && v[0] != '\0';
}

}  // namespace

void init(const char* game_id, const char* version) {
    std::lock_guard lk(g_mu);
    if (g_initialized) return;
    g_initialized = true;
    g_tracker.reset();
    g_last_presence.clear();
    g_save_load_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);

    if (game_id && game_id[0]) {
        rl_ach_set_info(game_id, (version && version[0]) ? version : "0.0.0");
    }
    const int connected = rl_ach_init("", nullptr, nullptr);
    const bool test_mode = has_env("RL_ACH_TEST");
    if (connected) {
        log("achievements: connected to RecompLauncher (%s %s)", game_id ? game_id : "", version ? version : "");
    } else if (test_mode) {
        log("achievements: RL_ACH_TEST mode active (%s %s)", game_id ? game_id : "", version ? version : "");
    } else {
        log("achievements: standby (not launched from RecompLauncher)");
    }
}

void frame() {
    rl_ach_frame();
}

void set_presence(const char* text) {
    const std::string next = (text && text[0]) ? std::string(text) : std::string();
    std::lock_guard lk(g_mu);
    if (!g_initialized) return;
    if (next == g_last_presence) return;
    g_last_presence = next;
    if (!next.empty()) {
        rl_ach_presence(next.c_str());
    }
}

void mark_save_loading() {
    std::lock_guard lk(g_mu);
    g_save_load_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
}

bool in_save_load_window() {
    std::lock_guard lk(g_mu);
    return std::chrono::steady_clock::now() < g_save_load_until;
}

void on_save_loaded(uint64_t achieve_mask, uint8_t boards_mask) {
    std::lock_guard lk(g_mu);
    if (!g_initialized) return;
    rl_ach_save_loaded();
    size_t earlier_count = 0;
    g_tracker.on_save_loaded(achieve_mask, boards_mask, [&](const char* event_name) {
        rl_ach_event_earlier(event_name);
        ++earlier_count;
    });
    log("achievements: save baseline loaded (achieve=0x%016llx boards=0x%02x, %zu earlier)",
        static_cast<unsigned long long>(achieve_mask), unsigned(boards_mask & kAllBoardsMask), earlier_count);
}

void on_live_achieve_mask(uint64_t achieve_mask) {
    std::lock_guard lk(g_mu);
    if (!g_initialized) return;
    const size_t emitted = g_tracker.on_live_achieve_mask(achieve_mask, [](const char* event_name) {
        log("achievements: unlocked %s", event_name);
        rl_ach_event(event_name);
    });
    (void)emitted;
}

void on_live_boards_mask(uint8_t boards_mask) {
    std::lock_guard lk(g_mu);
    if (!g_initialized) return;
    const size_t emitted = g_tracker.on_live_boards_mask(boards_mask, [](const char* event_name) {
        log("achievements: unlocked %s", event_name);
        rl_ach_event(event_name);
    });
    (void)emitted;
}

void shutdown() {
    std::lock_guard lk(g_mu);
    if (!g_initialized) return;
    g_initialized = false;
    g_last_presence.clear();
    g_tracker.reset();
    rl_ach_shutdown();
}

}  // namespace nx::achievements
