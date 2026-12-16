#ifdef NDEBUG
#undef NDEBUG
#endif
#include "nvn/nvn_button_labels.h"

#include <array>
#include <cassert>
#include <cstring>

namespace {

std::array<int, 16> preset_bindings(int preset) {
    std::array<int, 16> b{};
    for (size_t a = 0; a < b.size(); ++a) b[a] = nx::overlay::default_controller_binding(a, preset);
    return b;
}

bool same(const char* a, const char* b) { return a && b && std::strcmp(a, b) == 0; }

// The label the atlas cell of a game action shows in a style.
const char* cell_label(int style, int cell, const std::array<int, 16>& bindings) {
    return nx::nvn::physical_label(style, nx::nvn::atlas_cell_physical(cell, bindings));
}

}  // namespace

int main() {
    namespace o = nx::overlay;
    using nx::nvn::atlas_cell_physical;
    const auto standard = preset_bindings(0), nintendo = preset_bindings(1);
    constexpr int kA = 0, kB = 1, kX = 2, kY = 3, kL = 4, kZR = 7, kSL = 8, kPlus = 10, kMinus = 11;

    // Standard preset (0): the game's A is the pad's south button, as the labels always said.
    assert(same(cell_label(2, kA, standard), "A") && same(cell_label(2, kB, standard), "B"));
    assert(same(cell_label(5, kX, standard), "X") && same(cell_label(6, kY, standard), "Y"));
    // Nintendo positions (1, the default): A is east (Xbox B), B is south (Xbox A), X north, Y west.
    assert(same(cell_label(2, kA, nintendo), "B") && same(cell_label(2, kB, nintendo), "A"));
    assert(same(cell_label(2, kX, nintendo), "Y") && same(cell_label(2, kY, nintendo), "X"));
    assert(same(cell_label(5, kA, nintendo), "B") && same(cell_label(6, kB, nintendo), "A"));
    // PlayStation faces are symbols: the cell is drawn as the physical button (A -> Circle, B -> Cross).
    assert(atlas_cell_physical(kA, nintendo) == o::PhyEast && atlas_cell_physical(kB, nintendo) == o::PhySouth);
    assert(cell_label(3, kA, nintendo) == nullptr);
    // Shoulders, triggers, Start / Back and SL / SR.
    assert(same(cell_label(2, kL, nintendo), "LB") && same(cell_label(3, kL, nintendo), "L1"));
    assert(same(cell_label(5, kZR, nintendo), "R2") && same(cell_label(2, kZR, nintendo), "RT"));
    assert(atlas_cell_physical(kPlus, nintendo) == o::PhyStart && atlas_cell_physical(kMinus, nintendo) == o::PhyBack);
    assert(cell_label(2, kPlus, nintendo) == nullptr);  // the Menu symbol
    assert(same(cell_label(5, kSL, nintendo), "L1"));   // SL / SR keep the shoulder buttons
    // A custom remap follows: A on the left trigger, B on the right stick, + on the d-pad.
    auto custom = standard;
    custom[o::CtlA] = o::PhyTriggerL, custom[o::CtlB] = o::PhyStickR, custom[o::CtlPlus] = o::PhyUp;
    assert(same(cell_label(2, kA, custom), "LT") && same(cell_label(3, kA, custom), "L2"));
    assert(same(cell_label(6, kB, custom), "R3") && same(cell_label(2, kB, custom), "RS"));
    assert(atlas_cell_physical(kPlus, custom) == o::PhyUp && cell_label(2, kPlus, custom) == nullptr);
    // Out-of-range bindings are clamped, not read past the tables.
    custom[o::CtlA] = 99;
    assert(atlas_cell_physical(kA, custom) == o::PhyDown);
    return 0;
}
