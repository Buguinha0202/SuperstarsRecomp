#ifdef NDEBUG
#undef NDEBUG
#endif

#include "mps_guards.h"

#include <atomic>
#include <bit>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr uint64_t kGetBoneTranslationTarget = 0x4000170B84ull;

void test_null_intercept_and_sentinel() {
    nx::CPU c{};
    c.x[0] = 0;       // NULL Model*
    c.x[1] = 0xDEAD;  // Invalid bone name ptr; guard must NEVER dereference x[1].
    c.x[30] = 0x4000508Cull;
    for (int i = 0; i < 4; ++i) c.v[0].f32[i] = 42.0f + float(i);

    std::atomic<uint32_t> log_count{0};
    std::vector<uint64_t> logged_lrs;
    bool target_called = false;

    auto dispatch = [&](nx::CPU& cpu, uint64_t t, uint64_t target_addr) {
        if (nx::mps_guards::guard_null_get_bone_translation(
                cpu, t, target_addr, log_count, [&](uint64_t lr) { logged_lrs.push_back(lr); })) {
            return;
        }
        target_called = true;
    };

    dispatch(c, kGetBoneTranslationTarget, kGetBoneTranslationTarget);
    assert(!target_called);
    assert(logged_lrs.size() == 1 && logged_lrs[0] == 0x4000508Cull);
    assert(log_count.load(std::memory_order_relaxed) == 1);
    assert(c.v[0].f32[0] == FLT_MAX);
    assert(c.v[0].f32[1] == FLT_MAX);
    assert(c.v[0].f32[2] == FLT_MAX);
    assert(c.v[0].f32[3] == 0.0f);
    assert(c.x[1] == 0xDEAD);

    std::printf("[PASS] test_null_intercept_and_sentinel\n");
}

void test_rate_limiting() {
    std::atomic<uint32_t> log_count{0};
    uint32_t actual_logs = 0;

    for (uint32_t i = 0; i < 20; ++i) {
        nx::CPU c{};
        c.x[0] = 0;
        c.x[1] = 0xBAD0 + i;
        c.x[30] = 0x4000508Cull + i * 4;
        c.v[0].f32[0] = -1.0f;
        c.v[0].f32[1] = -2.0f;
        c.v[0].f32[2] = -3.0f;
        c.v[0].f32[3] = -4.0f;

        const bool intercepted = nx::mps_guards::guard_null_get_bone_translation(
            c, kGetBoneTranslationTarget, kGetBoneTranslationTarget, log_count,
            [&](uint64_t) { ++actual_logs; }, 5);
        assert(intercepted);
        assert(c.v[0].f32[0] == FLT_MAX && c.v[0].f32[1] == FLT_MAX &&
               c.v[0].f32[2] == FLT_MAX && c.v[0].f32[3] == 0.0f);
    }
    assert(actual_logs == 5);
    assert(log_count.load(std::memory_order_relaxed) == 20);

    std::printf("[PASS] test_rate_limiting\n");
}

void test_non_intercept_passthrough() {
    auto check_passthrough = [](uint64_t x0, uint64_t t, uint64_t target_addr) {
        nx::CPU c{};
        c.x[0] = x0;
        c.x[30] = 0x4000508Cull;
        c.v[0].f32[0] = 1.25f;
        c.v[0].f32[1] = 2.5f;
        c.v[0].f32[2] = 3.75f;
        c.v[0].f32[3] = 4.0f;

        std::atomic<uint32_t> log_count{0};
        bool logged = false;
        const bool intercepted = nx::mps_guards::guard_null_get_bone_translation(
            c, t, target_addr, log_count, [&](uint64_t) { logged = true; });
        assert(!intercepted);
        assert(!logged);
        assert(log_count.load(std::memory_order_relaxed) == 0);
        assert(c.v[0].f32[0] == 1.25f && c.v[0].f32[1] == 2.5f &&
               c.v[0].f32[2] == 3.75f && c.v[0].f32[3] == 4.0f);
    };

    check_passthrough(0x5000100000ull, kGetBoneTranslationTarget, kGetBoneTranslationTarget);  // c.x[0] != 0
    check_passthrough(0, kGetBoneTranslationTarget + 4, kGetBoneTranslationTarget);             // t != target_addr
    check_passthrough(0, kGetBoneTranslationTarget, 0);                                         // target_addr == 0

    std::printf("[PASS] test_non_intercept_passthrough\n");
}

struct ReplayResult {
    float s0_minigames;
    float s0_3d;
    uint8_t nf_minigames;
    uint8_t nf_3d;
    float min_dist_after;
};

ReplayResult replay_hsmg203_0x508c_0x50b0(const nx::V128& bone_v0, const nx::V128& p_ref_v2, float initial_min_dist_sq) {
    nx::V128 diff{};
    nx::V128 sq{};
    for (int i = 0; i < 4; ++i) {
        diff.f32[i] = bone_v0.f32[i] - p_ref_v2.f32[i];
        sq.f32[i] = diff.f32[i] * diff.f32[i];
    }

    // Exact reduction observed in mps_minigames_1.dll (hsmg203 0x508c..0x50b0): (dx^2 + dz^2) + (dy^2 + dw^2)
    const float s0_minigames = (sq.f32[0] + sq.f32[2]) + (sq.f32[1] + sq.f32[3]);
    // Standard 3D squared distance: dx^2 + dy^2 + dz^2
    const float s0_3d = sq.f32[0] + sq.f32[1] + sq.f32[2];

    nx::CPU c_mg{};
    nx::fcmp(c_mg, s0_minigames, initial_min_dist_sq);
    float min_after = initial_min_dist_sq;
    if (c_mg.nf == 1) {  // b.mi
        min_after = s0_minigames;
    }

    nx::CPU c_3d{};
    nx::fcmp(c_3d, s0_3d, initial_min_dist_sq);

    return {s0_minigames, s0_3d, c_mg.nf, c_3d.nf, min_after};
}

void test_hsmg203_min_distance_invariant() {
    const float coords[][4] = {
        {0.0f, 0.0f, 0.0f, 0.0f},
        {12.5f, -3.0f, 44.0f, 0.0f},
        {-1e5f, 1e5f, -1e5f, 1.0f},
    };
    const float min_dists[] = {FLT_MAX, 25.0f};

    nx::CPU guarded{};
    guarded.x[0] = 0;
    guarded.x[30] = 0x4000508Cull;
    std::atomic<uint32_t> log_count{0};
    assert(nx::mps_guards::guard_null_get_bone_translation(
        guarded, kGetBoneTranslationTarget, kGetBoneTranslationTarget, log_count, [](uint64_t) {}));

    for (const auto& pos : coords) {
        nx::V128 p_ref{};
        for (int i = 0; i < 4; ++i) p_ref.f32[i] = pos[i];

        for (float min_dist : min_dists) {
            const ReplayResult res = replay_hsmg203_0x508c_0x50b0(guarded.v[0], p_ref, min_dist);
            assert(std::isinf(res.s0_minigames) && res.s0_minigames > 0.0f);
            assert(std::isinf(res.s0_3d) && res.s0_3d > 0.0f);
            assert(res.nf_minigames == 0);
            assert(res.nf_3d == 0);
            assert(std::bit_cast<uint32_t>(res.min_dist_after) == std::bit_cast<uint32_t>(min_dist));
        }

        // Contrast against {0,0,0,0} and {1e9f,1e9f,1e9f,0}: both corrupt min_dist_sq == FLT_MAX (0x7F7FFFFF).
        nx::V128 zero_v{};
        zero_v.f32[0] = zero_v.f32[1] = zero_v.f32[2] = zero_v.f32[3] = 0.0f;
        const ReplayResult zero_res = replay_hsmg203_0x508c_0x50b0(zero_v, p_ref, FLT_MAX);
        assert(zero_res.nf_minigames == 1);
        assert(zero_res.nf_3d == 1);
        assert(std::bit_cast<uint32_t>(zero_res.min_dist_after) != 0x7F7FFFFFu);

        nx::V128 billion_v{};
        billion_v.f32[0] = billion_v.f32[1] = billion_v.f32[2] = 1e9f;
        billion_v.f32[3] = 0.0f;
        const ReplayResult billion_res = replay_hsmg203_0x508c_0x50b0(billion_v, p_ref, FLT_MAX);
        assert(billion_res.nf_minigames == 1);
        assert(billion_res.nf_3d == 1);
        assert(std::bit_cast<uint32_t>(billion_res.min_dist_after) != 0x7F7FFFFFu);
    }

    // Also confirm zero_v at origin corrupts a prior valid candidate (min_dist_sq == 25.0f).
    nx::V128 origin{};
    origin.f32[0] = origin.f32[1] = origin.f32[2] = origin.f32[3] = 0.0f;
    assert(replay_hsmg203_0x508c_0x50b0(origin, origin, 25.0f).nf_minigames == 1);

    std::printf("[PASS] test_hsmg203_min_distance_invariant\n");
}

}  // namespace

int main() {
    test_null_intercept_and_sentinel();
    test_rate_limiting();
    test_non_intercept_passthrough();
    test_hsmg203_min_distance_invariant();
    std::printf("ALL get_bone_translation_guard_test checks passed.\n");
    return 0;
}
