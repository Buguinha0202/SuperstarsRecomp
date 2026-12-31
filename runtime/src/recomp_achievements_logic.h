#pragma once
// Pure, header-only Mario Party Superstars achievement mapping and diff tracker.
// Kept independent of rl_achievements.h so standalone unit tests can exercise every transition directly.
#include <array>
#include <cstddef>
#include <cstdint>

namespace nx::achievements {

struct AchievementMapping {
    uint8_t flag_id;
    const char* event_name;
};

struct BoardMapping {
    uint8_t board_no;
    const char* event_name;
};

// Official offline Data House achievements (UnlockFlagAchieve bits 0..63).
// Gaps in the game's enum: 36, 37, 41, 43.
// Online-only achievements excluded so Mastered stays 100% reachable offline:
//   55 (Top-Tier Gamer - World Ranking top 1,000)
//   56 (Diligent Gamer - World Ranking top 10,000)
//   57 (Made the Ranks! - World Ranking top 50,000)
//   58 (Making Friends of Foes - 5,000 online applause)
//   59 (Crowd-Pleaser - 1,000 online applause)
inline constexpr std::array<AchievementMapping, 55> kMpsOfflineAchievements = {{
    {0, "ach_star_collector"},
    {1, "ach_celestial_compiler"},
    {2, "ach_galaxy_builder"},
    {3, "ach_coin_collector"},
    {4, "ach_coin_enthusiast"},
    {5, "ach_coin_tycoon"},
    {6, "ach_troublemaker"},
    {7, "ach_challenge_seeker"},
    {8, "ach_risk_taker"},
    {9, "ach_bowser_s_bff"},
    {10, "ach_rainmaker"},
    {11, "ach_generous_donor"},
    {12, "ach_star_thief"},
    {13, "ach_celestial_swindler"},
    {14, "ach_coin_thief"},
    {15, "ach_persistent_pickpocket"},
    {16, "ach_always_ready"},
    {17, "ach_doubles_champ"},
    {18, "ach_treasure_hunter"},
    {19, "ach_treasured_friend"},
    {20, "ach_coin_finder"},
    {21, "ach_starlit_destiny"},
    {22, "ach_star_doubler"},
    {23, "ach_bargain_shopper"},
    {24, "ach_empty_pockets"},
    {25, "ach_deadly_duelist"},
    {26, "ach_the_one_to_beat"},
    {27, "ach_conquered_the_king"},
    {28, "ach_bonus_hoarder"},
    {29, "ach_greedy_gardener"},
    {30, "ach_space_fugitive"},
    {31, "ach_bountiful_harvest"},
    {32, "ach_cheep_chomp_trainer"},
    {33, "ach_bringer_of_night"},
    {34, "ach_minigame_fan"},
    {35, "ach_minigame_pro"},
    {38, "ach_team_player"},
    {39, "ach_continuous_winner"},
    {40, "ach_peak_performer"},
    {42, "ach_coin_collecting_champ"},
    {44, "ach_puzzle_party_boss"},
    {45, "ach_block_star_boss"},
    {46, "ach_stick_and_spin_boss"},
    {47, "ach_super_star"},
    {48, "ach_coin_master"},
    {49, "ach_minigame_master"},
    {50, "ach_s_rank_legend"},
    {51, "ach_a_rank_master"},
    {52, "ach_10_streak_champion"},
    {53, "ach_5_streak_master"},
    {54, "ach_good_learner"},
    {60, "ach_golden_touch"},
    {61, "ach_puzzle_party_pro"},
    {62, "ach_block_star_pro"},
    {63, "ach_stick_and_spin_pro"},
}};

// GW_BOARD_NO order matching SaveData + 0x5ba (Original BGM unlock bits, set when finishing a full match on each board).
inline constexpr std::array<BoardMapping, 5> kMpsBoards = {{
    {0, "board_peach_birthday_cake"},
    {1, "board_space_land"},
    {2, "board_woody_woods"},
    {3, "board_yoshi_tropical_island"},
    {4, "board_horror_land"},
}};

inline constexpr uint8_t kAllBoardsMask = 0x1Fu;
inline constexpr const char* kAllBoardsClearedEvent = "all_5_boards_cleared";

class AchievementTracker {
public:
    uint64_t known_achieve_mask = 0;
    uint8_t known_boards_mask = 0;
    bool all_boards_emitted = false;
    bool baseline_loaded = false;

    void reset() {
        known_achieve_mask = 0;
        known_boards_mask = 0;
        all_boards_emitted = false;
        baseline_loaded = false;
    }

    template <typename EmitFn>
    void on_save_loaded(uint64_t achieve_mask, uint8_t boards_mask, EmitFn&& emit_earlier) {
        const uint8_t bm = uint8_t(boards_mask & kAllBoardsMask);
        known_achieve_mask |= achieve_mask;
        known_boards_mask |= bm;
        baseline_loaded = true;

        for (const auto& ach : kMpsOfflineAchievements) {
            if ((achieve_mask >> ach.flag_id) & 1ull) {
                emit_earlier(ach.event_name);
            }
        }
        for (const auto& board : kMpsBoards) {
            if ((bm >> board.board_no) & 1u) {
                emit_earlier(board.event_name);
            }
        }
        if (bm == kAllBoardsMask) {
            all_boards_emitted = true;
            emit_earlier(kAllBoardsClearedEvent);
        }
    }

    template <typename EmitFn>
    size_t on_live_achieve_mask(uint64_t new_mask, EmitFn&& emit_live) {
        const uint64_t added = new_mask & ~known_achieve_mask;
        if (!added) return 0;
        known_achieve_mask |= new_mask;

        size_t emitted = 0;
        for (const auto& ach : kMpsOfflineAchievements) {
            if ((added >> ach.flag_id) & 1ull) {
                emit_live(ach.event_name);
                ++emitted;
            }
        }
        return emitted;
    }

    template <typename EmitFn>
    size_t on_live_boards_mask(uint8_t new_mask, EmitFn&& emit_live) {
        const uint8_t bm = uint8_t(new_mask & kAllBoardsMask);
        const uint8_t added = uint8_t(bm & ~known_boards_mask);
        if (!added && (known_boards_mask != kAllBoardsMask || all_boards_emitted)) return 0;
        known_boards_mask |= bm;

        size_t emitted = 0;
        for (const auto& board : kMpsBoards) {
            if ((added >> board.board_no) & 1u) {
                emit_live(board.event_name);
                ++emitted;
            }
        }
        if (known_boards_mask == kAllBoardsMask && !all_boards_emitted) {
            all_boards_emitted = true;
            emit_live(kAllBoardsClearedEvent);
            ++emitted;
        }
        return emitted;
    }
};

}  // namespace nx::achievements
