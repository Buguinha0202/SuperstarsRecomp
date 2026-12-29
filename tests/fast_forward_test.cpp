#include <cassert>
#include <cstdio>

#include "fast_forward_logic.h"

namespace {

double simulate_display_fps(int speed, uint64_t guest_dt_ns, int frames = 480) {
    nx::ff::FastForwardPacer pacer;
    uint64_t now = 1'000'000'000ull;
    const uint64_t start = now;
    bool skip_next = false;
    int presented = 0;
    for (int i = 0; i < frames; ++i) {
        const bool do_present = !skip_next;
        if (do_present) ++presented;
        skip_next = pacer.should_skip_next(now, speed, do_present);
        now += guest_dt_ns;
    }
    const double seconds = double(now - start) / 1'000'000'000.0;
    return double(presented) / seconds;
}

}  // namespace

int main() {
    using nx::ff::FastForwardInputState;
    using nx::ff::clamp_speed;

    assert(clamp_speed(1) == 2);
    assert(clamp_speed(2) == 2);
    assert(clamp_speed(3) == 3);
    assert(clamp_speed(4) == 4);
    assert(clamp_speed(10) == 4);

    // Timeout / sleep scaling.
    using nx::ff::scale_timeout_ns;
    assert(scale_timeout_ns(16'000'000, false, 4) == 16'000'000);
    assert(scale_timeout_ns(16'000'000, true, 2) == 8'000'000);
    assert(scale_timeout_ns(15'000'000, true, 3) == 5'000'000);
    assert(scale_timeout_ns(16'000'000, true, 4) == 4'000'000);
    assert(scale_timeout_ns(0, true, 4) == 0);
    assert(scale_timeout_ns(-1, true, 4) == -1);
    assert(scale_timeout_ns(1, true, 4) == 1);
    std::puts("[PASS] scale_timeout_ns");

    // 4x at 240/180/120/90 guest FPS must never drop below ~58 FPS.
    const double fps_4x_240 = simulate_display_fps(4, 4'166'667ull);
    const double fps_4x_180 = simulate_display_fps(4, 5'555'556ull);
    const double fps_4x_120 = simulate_display_fps(4, 8'333'333ull);
    const double fps_4x_90 = simulate_display_fps(4, 11'111'111ull);
    const double fps_4x_67 = simulate_display_fps(4, 15'000'000ull);
    std::printf("4x display FPS: @240=%.1f @180=%.1f @120=%.1f @90=%.1f @67=%.1f\n",
                fps_4x_240, fps_4x_180, fps_4x_120, fps_4x_90, fps_4x_67);
    assert(fps_4x_240 >= 58.0 && fps_4x_240 <= 65.0);
    assert(fps_4x_180 >= 58.0);
    assert(fps_4x_120 >= 58.0);
    assert(fps_4x_90 >= 58.0);
    assert(fps_4x_67 >= 58.0);

    // 3x and 2x pacing.
    const double fps_3x_180 = simulate_display_fps(3, 5'555'556ull);
    const double fps_3x_120 = simulate_display_fps(3, 8'333'333ull);
    const double fps_2x_120 = simulate_display_fps(2, 8'333'333ull);
    const double fps_2x_90 = simulate_display_fps(2, 11'111'111ull);
    std::printf("3x display FPS: @180=%.1f @120=%.1f | 2x: @120=%.1f @90=%.1f\n",
                fps_3x_180, fps_3x_120, fps_2x_120, fps_2x_90);
    assert(fps_3x_180 >= 58.0);
    assert(fps_3x_120 >= 58.0);
    assert(fps_2x_120 >= 58.0);
    assert(fps_2x_90 >= 58.0);
    std::puts("[PASS] FastForwardPacer keeps >= 60 FPS across 2x/3x/4x");

    // Hold mode.
    FastForwardInputState in;
    assert(!in.update(false, 0, true));
    assert(in.update(true, 0, true));
    assert(in.update(true, 0, true));
    assert(!in.update(false, 0, true));
    assert(!in.update(true, 0, false));  // blocked when disallowed (Online/LAN)
    std::puts("[PASS] FastForwardInputState Hold mode");

    // Toggle mode.
    assert(!in.update(false, 1, true));
    assert(in.update(true, 1, true));
    assert(in.update(true, 1, true));    // held down stays ON
    assert(in.update(false, 1, true));   // released stays ON
    assert(!in.update(false, 1, false)); // disallowed clears latch immediately
    assert(!in.update(false, 1, true));  // stays OFF when allowed again
    assert(in.update(true, 1, true));    // rising edge turns ON again
    assert(!in.update(true, 1, true) == false);
    assert(in.update(false, 1, true));
    assert(!in.update(true, 1, true));   // second rising edge turns OFF
    std::puts("[PASS] FastForwardInputState Toggle mode & Online/LAN lock");

    // Gamepad combo checks.
    using nx::ff::clamp_pad_combo;
    using nx::ff::pad_combo_down;
    constexpr uint64_t kL = 1ull << 0, kR = 1ull << 1, kZL = 1ull << 2, kZR = 1ull << 3;
    constexpr uint64_t kL3 = 1ull << 4, kR3 = 1ull << 5;
    assert(clamp_pad_combo(-1) == 0);
    assert(clamp_pad_combo(0) == 0);
    assert(clamp_pad_combo(2) == 2);
    assert(clamp_pad_combo(9) == 3);
    assert(!pad_combo_down(kL3 | kR3 | kZL | kZR | kL | kR, 0, kL3, kR3, kL, kR, kZL, kZR));
    assert(!pad_combo_down(kL3, 1, kL3, kR3, kL, kR, kZL, kZR));
    assert(!pad_combo_down(kR3, 1, kL3, kR3, kL, kR, kZL, kZR));
    assert(pad_combo_down(kL3 | kR3, 1, kL3, kR3, kL, kR, kZL, kZR));
    assert(!pad_combo_down(kZL, 2, kL3, kR3, kL, kR, kZL, kZR));
    assert(pad_combo_down(kZL | kZR, 2, kL3, kR3, kL, kR, kZL, kZR));
    assert(!pad_combo_down(kL | kR | kZL, 3, kL3, kR3, kL, kR, kZL, kZR));
    assert(pad_combo_down(kL | kR | kZL | kZR, 3, kL3, kR3, kL, kR, kZL, kZR));
    std::puts("[PASS] pad_combo_down (Off, L3+R3, ZL+ZR, L+R+ZL+ZR)");

    std::puts("ALL FAST FORWARD TESTS PASSED");
    return 0;
}
