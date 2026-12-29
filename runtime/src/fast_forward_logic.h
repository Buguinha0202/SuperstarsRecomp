#pragma once

#include <algorithm>
#include <cstdint>

namespace nx::ff {

inline int clamp_speed(int speed) {
    if (speed <= 2) return 2;
    if (speed == 3) return 3;
    return 4;
}

inline int clamp_pad_combo(int combo) { return std::clamp(combo, 0, 3); }

// combo: 0=Off, 1=L3+R3, 2=ZL+ZR, 3=L+R+ZL+ZR
inline bool pad_combo_down(uint64_t buttons, int combo,
                           uint64_t lstick, uint64_t rstick,
                           uint64_t l, uint64_t r, uint64_t zl, uint64_t zr) {
    switch (clamp_pad_combo(combo)) {
        case 1: return (buttons & (lstick | rstick)) == (lstick | rstick);
        case 2: return (buttons & (zl | zr)) == (zl | zr);
        case 3: return (buttons & (l | r | zl | zr)) == (l | r | zl | zr);
        default: return false;
    }
}

inline int64_t scale_timeout_ns(int64_t ns, bool ff_active, int speed) {
    if (!ff_active || ns <= 0) return ns;
    return std::max<int64_t>(1, ns / clamp_speed(speed));
}

// Decides whether the *next* guest frame should skip GPU replay/present during Fast-Forward so that
// the display stays at ~60 FPS across 2x/3x/4x speeds and varying CPU frame rates instead of collapsing to ~30 FPS.
struct FastForwardPacer {
    bool active = false;
    uint64_t frame_count = 0;
    uint64_t last_present_ns = 0;
    uint64_t last_frame_ns = 0;
    uint64_t ewma_frame_ns = 0;

    void reset() {
        active = false;
        frame_count = 0;
        last_present_ns = 0;
        last_frame_ns = 0;
        ewma_frame_ns = 0;
    }

    // Call once per guest QueuePresentTexture while fast-forward is enabled.
    // Returns true if the next frame's GPU work should be skipped.
    bool should_skip_next(uint64_t now_ns, int speed_in, bool presented_this_frame) {
        const int speed = clamp_speed(speed_in);
        if (!active) {
            active = true;
            frame_count = 0;
            last_frame_ns = now_ns;
            last_present_ns = presented_this_frame ? now_ns : 0;
            ewma_frame_ns = 16'666'667ull / uint64_t(speed);
        } else {
            const uint64_t dt = now_ns > last_frame_ns ? (now_ns - last_frame_ns) : 0;
            if (dt > 0) {
                ewma_frame_ns = std::clamp<uint64_t>((ewma_frame_ns * 3 + dt) / 4, 1'000'000ull, 20'000'000ull);
            }
            last_frame_ns = now_ns;
            if (presented_this_frame) last_present_ns = now_ns;
        }

        const bool must_present_cadence = ((frame_count + 1) % uint64_t(speed)) == 0;
        ++frame_count;
        if (must_present_cadence || last_present_ns == 0) return false;

        const uint64_t elapsed_since_present = now_ns > last_present_ns ? (now_ns - last_present_ns) : 0;
        // Present the next frame if skipping it would push the interval past 60 Hz (~16.7-20 ms).
        if (elapsed_since_present + ewma_frame_ns >= 15'000'000ull) return false;
        if (elapsed_since_present + ewma_frame_ns * 2 > 20'000'000ull) return false;
        return true;
    }
};

// Handles Hold (mode == 0) vs Toggle (mode == 1) activation with automatic disable when disallowed (e.g. Online/LAN).
struct FastForwardInputState {
    bool active = false;
    bool prev_down = false;

    void force_off() { active = false; }

    bool update(bool key_down, int mode, bool allowed) {
        if (!allowed) {
            active = false;
            prev_down = key_down;
            return false;
        }
        if (mode == 1) {
            if (key_down && !prev_down) active = !active;
            prev_down = key_down;
            return active;
        }
        prev_down = key_down;
        active = key_down;
        return active;
    }
};

}  // namespace nx::ff
