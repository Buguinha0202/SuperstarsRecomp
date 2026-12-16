#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace nx::plat {

// Button prompt icon styles: the `button_icons` setting (0 = Auto) and ButtonPromptConfig::style. The numbers are
// stored in pc-settings.ini, so new styles only ever get appended.
enum ButtonIconStyle : int {
    kIconsAuto = 0,
    kIconsNintendo = 1,
    kIconsXbox = 2,
    kIconsPlayStation = 3,
    kIconsKeyboard = 4,
    kIconsSteamDeck = 5,
    kIconsSteamController = 6,
    kIconsLast = kIconsSteamController,
};

// A style a connected controller can have (everything but Auto and Keyboard).
inline bool is_pad_icon_style(int style) {
    return style >= kIconsNintendo && style <= kIconsLast && style != kIconsKeyboard;
}

// Prompt style for a connected gamepad, from its SDL name, the style its SDL_GamepadType implies (0 when the type
// says nothing) and its USB vendor / product ids. The name goes first: under Steam Input every controller is a
// stand-in pad, and the Valve ones report SDL_GAMEPAD_TYPE_UNKNOWN while keeping a descriptive name (and their
// ids). A gamepad nothing recognises gets Xbox prompts (SDL's standard layout), never Keyboard keycaps.
inline int gamepad_icon_style(const char* name, int type_style, uint16_t vendor, uint16_t product) {
    std::string lower;
    for (const unsigned char ch : std::string_view(name ? name : "")) lower.push_back(char(std::tolower(ch)));
    const auto has = [&](const char* s) { return lower.find(s) != std::string::npos; };
    if (has("steam deck")) return kIconsSteamDeck;
    if (has("steam controller")) return kIconsSteamController;
    if (has("xbox") || has("xinput")) return kIconsXbox;
    // (not Sony's bare "Wireless Controller": third-party pads use that name too; Sony's own match by type or id)
    if (has("dualsense") || has("dualshock") || has("playstation") || has("ps5") || has("ps4"))
        return kIconsPlayStation;
    if (has("nintendo") || has("switch") || has("joy-con") || has("pro controller")) return kIconsNintendo;
    if (is_pad_icon_style(type_style)) return type_style;
    constexpr uint16_t kValve = 0x28DE, kSony = 0x054C, kNintendo = 0x057E;
    constexpr uint16_t kSteamDeck = 0x1205, kSteamVirtualGamepad = 0x11FF;  // the latter is any pad, as XInput
    if (vendor == kValve && product == kSteamDeck) return kIconsSteamDeck;
    if (vendor == kValve && product != kSteamVirtualGamepad) return kIconsSteamController;
    if (vendor == kSony) return kIconsPlayStation;
    if (vendor == kNintendo) return kIconsNintendo;
    return kIconsXbox;
}

}  // namespace nx::plat
