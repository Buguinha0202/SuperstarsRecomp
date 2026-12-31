#pragma once
#include <cstdint>

namespace nx::achievements {

// Initializes RecompAchievements SDK (no-op outside RecompLauncher unless RL_ACH_TEST is set).
void init(const char* game_id, const char* version);

// Processes launcher IPC messages; safe to call once per presented frame.
void frame();

// Updates RecompLauncher rich presence line (deduplicated).
void set_presence(const char* text);

// Signals that the game is loading or just loaded a save file (protects against false live bursts).
void mark_save_loading();

// Reports loaded save baseline (marks already-earned achievements as event_earlier / non-Ranked).
void on_save_loaded(uint64_t achieve_mask, uint8_t boards_mask);

// Reports current live UnlockFlagAchieve (64-bit) mask; emits only newly unlocked offline bits.
void on_live_achieve_mask(uint64_t achieve_mask);

// Reports current live Original BGM / boards-completed (5-bit) mask; emits newly completed boards + win event.
void on_live_boards_mask(uint8_t boards_mask);

// Returns true if the tracker is currently inside the save-load grace window.
bool in_save_load_window();

// Shuts down RecompAchievements IPC cleanly.
void shutdown();

}  // namespace nx::achievements
