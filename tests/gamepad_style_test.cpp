#ifdef NDEBUG
#undef NDEBUG
#endif
#include "gamepad_style.h"

#include <cassert>

int main() {
    using namespace nx::plat;
    // What SDL reports under Steam Input on SteamOS (name, type style, vendor, product)
    assert(gamepad_icon_style("Steam Deck Controller", 0, 0x28DE, 0x1205) == kIconsSteamDeck);
    assert(gamepad_icon_style("Steam Controller", 0, 0x28DE, 0x1302) == kIconsSteamController);
    assert(gamepad_icon_style("Xbox Series X Controller", kIconsXbox, 0x045E, 0x0B12) == kIconsXbox);
    assert(gamepad_icon_style("PlayStation 5 controller White", kIconsPlayStation, 0x054C, 0x0CE6) ==
           kIconsPlayStation);
    // The name wins over the type; a bare "Wireless Controller" is Sony's only when the ids say so
    assert(gamepad_icon_style("Steam Deck Controller", kIconsXbox, 0x28DE, 0x1205) == kIconsSteamDeck);
    assert(gamepad_icon_style("Xbox Wireless Controller", 0, 0x045E, 0x0B13) == kIconsXbox);
    assert(gamepad_icon_style("Wireless Controller", 0, 0x054C, 0x09CC) == kIconsPlayStation);
    assert(gamepad_icon_style("Wireless Controller", 0, 0x2DC8, 0x6012) == kIconsXbox);
    assert(gamepad_icon_style("Nintendo Switch Pro Controller", 0, 0x057E, 0x2009) == kIconsNintendo);
    // No telling name: the type, then the ids
    assert(gamepad_icon_style("Generic Pad", kIconsPlayStation, 0, 0) == kIconsPlayStation);
    assert(gamepad_icon_style(nullptr, 0, 0x28DE, 0x1205) == kIconsSteamDeck);
    assert(gamepad_icon_style("", 0, 0x28DE, 0x1102) == kIconsSteamController);
    assert(gamepad_icon_style("", 0, 0x28DE, 0x1142) == kIconsSteamController);
    assert(gamepad_icon_style("", 0, 0x054C, 0x0CE6) == kIconsPlayStation);
    // Anything else is a gamepad all the same: Xbox prompts, never Keyboard (Steam's virtual pad included)
    assert(gamepad_icon_style("Steam Virtual Gamepad", 0, 0x28DE, 0x11FF) == kIconsXbox);
    assert(gamepad_icon_style("Generic Pad", 0, 0x1234, 0x5678) == kIconsXbox);
    assert(gamepad_icon_style(nullptr, 0, 0, 0) == kIconsXbox);
    assert(!is_pad_icon_style(kIconsAuto) && !is_pad_icon_style(kIconsKeyboard));
    assert(is_pad_icon_style(kIconsSteamDeck) && is_pad_icon_style(kIconsSteamController));
    return 0;
}
