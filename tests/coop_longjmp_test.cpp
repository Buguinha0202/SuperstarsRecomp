#include <cassert>
#include <cstdint>
#include <cstdio>
#include <nx/cpu.h>

#if defined(_WIN32)
#include <windows.h>
#endif

// Stubs required by headers only if referenced (none called in this standalone test).
namespace nx {
void call(CPU&, uint64_t) {}
void unimpl(CPU&, uint64_t, const char*) { std::abort(); }
void svc(CPU&, uint32_t, uint64_t) {}
uint64_t mrs(CPU&, uint32_t) { return 0; }
void msr(CPU&, uint32_t, uint64_t) {}
void trace_sp(CPU&, uint64_t) {}
}  // namespace nx

namespace {

int g_lsda_hit = 0;
int g_unwind_cleanup_hit = 0;

void guest_longjmp(nx::CPU& c) {
    c.unwind_exc = c.x[0];
    c.unwind_val = uint32_t(c.x[1]) ? uint32_t(c.x[1]) : 1u;
    c.unwinding = 2;
}

void guest_cxa_throw(nx::CPU& c) {
    c.unwind_exc = c.x[0];
    c.unwinding = 1;
}

void inner_lsda_frame(nx::CPU& c, bool do_cpp_throw, uint64_t jmp_buf, uint64_t val) {
    const uint64_t _ux19 = c.x[19];
    const nx::V128 _uv8 = c.v[8];
    c.x[19] = 0xDEADBEEF12345678ull;
    c.v[8].u64[0] = 0x0102030405060708ull;
    if (do_cpp_throw) {
        c.x[0] = 0xCAFEBABEull;
        guest_cxa_throw(c);
    } else {
        c.x[0] = jmp_buf;
        c.x[1] = val;
        guest_longjmp(c);
    }
    // Mirrors recomp/emit.py _unwind_after_call() with LSDA landing pad:
    if (c.unwinding) [[unlikely]] {
        if (c.unwinding == 1) {
            c.unwinding = 0;
            c.x[0] = c.unwind_exc;
            c.x[1] = 1;
            goto L_LANDING_PAD;
        }
        goto L_UNWIND_;
    }
    return;
L_LANDING_PAD:;
    ++g_lsda_hit;
    assert(c.x[0] == 0xCAFEBABEull);
    assert(c.x[1] == 1);
    return;
L_UNWIND_:;
    ++g_unwind_cleanup_hit;
    if (c.unwinding == 1) {
        c.x[19] = _ux19;
        c.v[8] = _uv8;
    }
    return;
}

void middle_tail_call(nx::CPU& c, uint64_t jmp_buf, uint64_t val) {
    // Mirrors goto_or_tail() in a function with has_setjmp = true (tail call propagates unwinding).
    inner_lsda_frame(c, false, jmp_buf, val);
    if (c.unwinding) [[unlikely]] goto L_UNWIND_;
    return;
L_UNWIND_:;
    return;
}

void multi_setjmp_caller(nx::CPU& c) {
    nx::JmpState js_[2];
    const uint64_t buf0 = 0x5000010000ull;
    const uint64_t buf1 = 0x5000020000ull;
    int before_lsda = 0;

    // Site 0: longjmp with val == 0 must return 1 and restore x19..x31 + d8..d15.
    c.x[0] = buf0;
    c.x[19] = 0x1111222233334444ull;
    c.x[29] = 0x6A00FFF000ull;
    c.x[30] = 0x4000123456ull;
    c.x[31] = 0x6A00FFE000ull;
    c.v[8].u64[0] = 0x3FF0000000000000ull;
    c.v[15].u64[0] = 0x400921FB54442D18ull;
    js_[0].save(c);
    c.x[0] = 0;
L_SITE_0:;
    if (uint32_t(c.x[0]) == 0) {
        // Clobber callee-saved regs before longjmp.
        c.x[19] = 0xBAD0;
        c.x[31] = 0xBAD1;
        c.v[8].u64[0] = 0;
        c.v[15].u64[0] = 0;
        middle_tail_call(c, buf0, 0);
        if (c.unwinding) [[unlikely]] goto L_UNWIND_;
        assert(false && "expected longjmp at site 0");
    }
    assert(c.x[0] == 1);
    assert(c.x[19] == 0x1111222233334444ull);
    assert(c.x[29] == 0x6A00FFF000ull);
    assert(c.x[30] == 0x4000123456ull);
    assert(c.x[31] == 0x6A00FFE000ull);
    assert(c.v[8].u64[0] == 0x3FF0000000000000ull);
    assert(c.v[15].u64[0] == 0x400921FB54442D18ull);

    // Site 1: longjmp with val == 42 must resume at site 1, not site 0.
    c.x[0] = buf1;
    c.x[20] = 0xAAAABBBBCCCCDDDDull;
    js_[1].save(c);
    c.x[0] = 0;
L_SITE_1:;
    if (uint32_t(c.x[0]) == 0) {
        c.x[20] = 0xDEAD;
        inner_lsda_frame(c, false, buf1, 42);
        if (c.unwinding) [[unlikely]] goto L_UNWIND_;
        assert(false && "expected longjmp at site 1");
    }
    assert(c.x[0] == 42);
    assert(c.x[20] == 0xAAAABBBBCCCCDDDDull);

    // C++ unwind (unwinding == 1) must still hit the LSDA landing pad.
    before_lsda = g_lsda_hit;
    inner_lsda_frame(c, true, buf1, 99);
    if (c.unwinding) [[unlikely]] goto L_UNWIND_;
    assert(g_lsda_hit == before_lsda + 1);

    // Unmatched longjmp must propagate out with unwinding == 2 intact.
    inner_lsda_frame(c, false, 0x5000999999ull, 7);
    if (c.unwinding) [[unlikely]] goto L_UNWIND_;
    assert(false && "expected unmatched longjmp to propagate");
    return;

L_UNWIND_:;
    if (c.unwinding == 2) {
        for (int k = 0; k < 2; k++) {
            if (js_[k].buf && js_[k].buf == c.unwind_exc) {
                c.unwinding = 0;
                js_[k].restore(c);
                c.x[0] = c.unwind_val;
                switch (k) {
                    case 0: goto L_SITE_0;
                    case 1: goto L_SITE_1;
                    default: break;
                }
            }
        }
        return;
    }
    return;
}

void run_all_checks() {
    g_lsda_hit = 0;
    g_unwind_cleanup_hit = 0;
    nx::CPU c{};
    multi_setjmp_caller(c);
    assert(c.unwinding == 2);
    assert(c.unwind_exc == 0x5000999999ull);
    assert(c.unwind_val == 7);
    assert(g_lsda_hit == 1);
    assert(g_unwind_cleanup_hit == 3);
}

#if defined(_WIN32)
void* g_root_fiber = nullptr;
bool g_fiber_ok = false;

VOID WINAPI test_fiber_proc(PVOID) {
    run_all_checks();
    g_fiber_ok = true;
    SwitchToFiber(g_root_fiber);
}
#endif

}  // namespace

int main() {
    run_all_checks();
    std::printf("coop_longjmp_test: thread checks passed\n");

#if defined(_WIN32)
    g_root_fiber = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(nullptr);
    assert(g_root_fiber != nullptr);
    void* f = CreateFiber(256 * 1024, test_fiber_proc, nullptr);
    assert(f != nullptr);
    SwitchToFiber(f);
    DeleteFiber(f);
    assert(g_fiber_ok);
    std::printf("coop_longjmp_test: Win32 fiber checks passed\n");
#endif
    return 0;
}
