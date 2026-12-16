#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace nx {

// Remaps Switch controller button PUA codepoints in `shared_5.ttf` to match `style`
// (1 Nintendo, 2 Xbox, 3 PlayStation, 4 Keyboard, 5 Steam Deck, 6 Steam Controller) and `action_to_physical`
// (16 entries mapping overlay::Control -> overlay::Physical 0..15). Leaves `ttf` untouched and returns false when
// the font lacks that style's physical glyph set (0xE200 + 16 per style; the Steam styles share 0xE240..0xE24F)
// or is invalid.
bool remap_button_font_cmap(std::vector<uint8_t>& ttf, int style, const std::array<int, 16>& action_to_physical);

}  // namespace nx
