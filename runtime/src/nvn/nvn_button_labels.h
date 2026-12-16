// Which physical button each cell of the game's button icon atlas shows (nvn_button_icons.cpp), apart from Vulkan so
// it can be tested on its own. The atlas cells are the game's actions in Switch order; the player's bindings
// (overlay::Control -> overlay::Physical, as in ButtonPromptConfig) say which physical button does each, so a cell
// is drawn as that button: on the default Nintendo-position preset the game's A is the pad's east button.
#pragma once

#include <algorithm>
#include <array>

#include "../overlay/settings.h"

namespace nx::nvn {

constexpr int kAtlasCells = 12;  // A, B, X, Y, L, R, ZL, ZR, SL, SR, +, -

// The game action (overlay::Control) a cell prompts for; -1 for SL / SR, which no binding moves.
inline int atlas_cell_action(int cell) {
    if (cell >= 0 && cell <= 7) return cell;  // A..ZR are Control 0..7
    if (cell == 10) return overlay::CtlPlus;
    if (cell == 11) return overlay::CtlMinus;
    return -1;
}

// The physical button (overlay::Physical) a cell is drawn as. SL / SR keep the shoulder buttons they showed before.
inline int atlas_cell_physical(int cell, const std::array<int, 16>& bindings) {
    const int action = atlas_cell_action(cell);
    if (action < 0) return cell == 8 ? overlay::PhyShoulderL : overlay::PhyShoulderR;
    return std::clamp(bindings[size_t(action)], 0, int(overlay::kControlCount) - 1);
}

// The text a physical button carries in a prompt style (2 Xbox, 3 PlayStation, 5 / 6 Steam); nullptr when it is
// drawn as a symbol instead (PlayStation face shapes, Menu / View, the d-pad).
inline const char* physical_label(int style, int physical) {
    static constexpr const char* kXbox[16] = {"A",  "B",  "X",  "Y",  "LB", "RB", "LT", "RT",
                                              nullptr, nullptr, "LS", "RS", nullptr, nullptr, nullptr, nullptr};
    static constexpr const char* kPs[16] = {nullptr, nullptr, nullptr, nullptr, "L1", "R1", "L2", "R2",
                                            nullptr, nullptr, "L3", "R3", nullptr, nullptr, nullptr, nullptr};
    // the Steam Controller's printed labels match the Deck's
    static constexpr const char* kSteam[16] = {"A",  "B",  "X",  "Y",  "L1", "R1", "L2", "R2",
                                               nullptr, nullptr, "L3", "R3", nullptr, nullptr, nullptr, nullptr};
    if (physical < 0 || physical >= 16) return nullptr;
    if (style == 3) return kPs[physical];
    if (style == 5 || style == 6) return kSteam[physical];
    return kXbox[physical];
}

}  // namespace nx::nvn
