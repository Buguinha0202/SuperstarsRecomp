#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include <rl_achievements.h>
#include "recomp_achievements_logic.h"

namespace {

void test_tracker_save_baseline() {
    nx::achievements::AchievementTracker tracker;
    std::vector<std::string> earlier;
    std::vector<std::string> live;

    // Include bit 0 (Star Collector), bit 47 (Super Star), online bit 55 (must be ignored), gap bit 36 (ignored),
    // and boards 0 + 3 (Peach + Yoshi).
    const uint64_t save_ach = (1ull << 0) | (1ull << 47) | (1ull << 55) | (1ull << 36);
    const uint8_t save_boards = (1u << 0) | (1u << 3);

    tracker.on_save_loaded(save_ach, save_boards, [&](const char* ev) { earlier.emplace_back(ev); });
    assert(earlier.size() == 4);
    assert(earlier[0] == "ach_star_collector");
    assert(earlier[1] == "ach_super_star");
    assert(earlier[2] == "board_peach_birthday_cake");
    assert(earlier[3] == "board_yoshi_tropical_island");

    // Re-reporting the same bits live must emit nothing.
    assert(tracker.on_live_achieve_mask(save_ach, [&](const char* ev) { live.emplace_back(ev); }) == 0);
    assert(tracker.on_live_boards_mask(save_boards, [&](const char* ev) { live.emplace_back(ev); }) == 0);
    assert(live.empty());

    // Unlocking online-only bits (55..59) or enum gaps (36, 37, 41, 43) live must emit nothing.
    const uint64_t ignored_bits =
        (1ull << 36) | (1ull << 37) | (1ull << 41) | (1ull << 43) |
        (1ull << 55) | (1ull << 56) | (1ull << 57) | (1ull << 58) | (1ull << 59);
    assert(tracker.on_live_achieve_mask(save_ach | ignored_bits, [&](const char* ev) { live.emplace_back(ev); }) == 0);
    assert(live.empty());

    // Unlocking one new offline achievement live emits exactly once.
    const uint64_t next_ach = save_ach | (1ull << 48);
    assert(tracker.on_live_achieve_mask(next_ach, [&](const char* ev) { live.emplace_back(ev); }) == 1);
    assert(live.size() == 1 && live[0] == "ach_coin_master");
    assert(tracker.on_live_achieve_mask(next_ach, [&](const char* ev) { live.emplace_back(ev); }) == 0);

    // Completing remaining boards emits each board and then all_5_boards_cleared on the 5th.
    live.clear();
    assert(tracker.on_live_boards_mask(save_boards | (1u << 1) | (1u << 2),
                                       [&](const char* ev) { live.emplace_back(ev); }) == 2);
    assert(live[0] == "board_space_land");
    assert(live[1] == "board_woody_woods");

    live.clear();
    assert(tracker.on_live_boards_mask(0x1Fu, [&](const char* ev) { live.emplace_back(ev); }) == 2);
    assert(live[0] == "board_horror_land");
    assert(live[1] == "all_5_boards_cleared");

    // Idempotent once all 5 boards are cleared.
    assert(tracker.on_live_boards_mask(0x1Fu, [&](const char* ev) { live.emplace_back(ev); }) == 0);
}

void test_tracker_all_boards_from_save() {
    nx::achievements::AchievementTracker tracker;
    std::vector<std::string> earlier;
    tracker.on_save_loaded(0, 0x1Fu, [&](const char* ev) { earlier.emplace_back(ev); });
    assert(earlier.size() == 6);
    assert(earlier.back() == "all_5_boards_cleared");

    size_t live_count = 0;
    tracker.on_live_boards_mask(0x1Fu, [&](const char*) { ++live_count; });
    assert(live_count == 0);
}

void test_sdk_list_integration() {
    const char* list_path = std::getenv("RL_ACH_TEST");
    const char* log_path = std::getenv("RL_ACH_TEST_LOG");
    if (!list_path || !*list_path) {
        std::puts("mps_achievements_test: RL_ACH_TEST not set, skipping SDK list verification");
        return;
    }

    rl_ach_set_info("SuperstarsRecomp", "0.8.0");
    rl_ach_init("", nullptr, nullptr);
    rl_ach_save_loaded();
    rl_ach_presence("Playing Space Land");

    nx::achievements::AchievementTracker tracker;
    const uint64_t all_ach = ~0ull;
    size_t emitted = 0;
    emitted += tracker.on_live_achieve_mask(all_ach, [](const char* ev) { rl_ach_event(ev); });
    emitted += tracker.on_live_boards_mask(0x1Fu, [](const char* ev) { rl_ach_event(ev); });
    assert(emitted == 61);
    rl_ach_frame();
    rl_ach_shutdown();

    if (log_path && *log_path) {
        std::ifstream f(log_path);
        assert(f.is_open());
        std::string line;
        size_t problems = 0;
        size_t unlocks = 0;
        while (std::getline(f, line)) {
            if (line.find("PROBLEM") != std::string::npos) {
                std::fprintf(stderr, "RL_ACH_TEST PROBLEM: %s\n", line.c_str());
                ++problems;
            }
            if (line.find("UNLOCK") != std::string::npos || line.find("Unlocked") != std::string::npos ||
                line.find("unlocked") != std::string::npos) {
                ++unlocks;
            }
        }
        assert(problems == 0);
        std::printf("mps_achievements_test: RL_ACH_TEST verified %zu emitted events, %zu unlock log lines, 0 problems\n",
                    emitted, unlocks);
        assert(unlocks == 61);
    }
}

}  // namespace

int main() {
    test_tracker_save_baseline();
    test_tracker_all_boards_from_save();
    test_sdk_list_integration();
    std::puts("mps_achievements_test: OK");
    return 0;
}
