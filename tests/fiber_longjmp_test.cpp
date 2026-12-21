#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <nx/runtime.h>

namespace {

std::unordered_map<std::string, nx::HleFn>& hle_registry() {
    static std::unordered_map<std::string, nx::HleFn> map;
    return map;
}

nx::CPU g_root_cpu{};

using EntryFn = void (*)(nx::CPU&);
std::unordered_map<uint64_t, EntryFn>& entry_registry() {
    static std::unordered_map<uint64_t, EntryFn> map;
    return map;
}

nx::HleFn must_hle(const char* name) {
    auto it = hle_registry().find(name);
    assert(it != hle_registry().end() && "missing HLE registration");
    return it->second;
}

uint8_t fiber_status(uint64_t fiber_ptr) {
    return nx::ld<uint8_t>(fiber_ptr + 0x20);
}

void init_fiber(uint64_t fiber_ptr, uint64_t entry, uint64_t arg, void* stack, uint64_t stack_size) {
    nx::CPU tmp{};
    tmp.x[0] = fiber_ptr;
    tmp.x[1] = entry;
    tmp.x[2] = arg;
    tmp.x[3] = reinterpret_cast<uint64_t>(stack);
    tmp.x[4] = stack_size;
    must_hle("_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi")(tmp);
}

void switch_to_fiber(nx::CPU& c, uint64_t target_fiber) {
    c.x[0] = target_fiber;
    must_hle("_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE")(c);
}

void finalize_fiber(uint64_t fiber_ptr) {
    nx::CPU tmp{};
    tmp.x[0] = fiber_ptr;
    must_hle("_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE")(tmp);
}

uint64_t get_current_fiber() {
    nx::CPU tmp{};
    must_hle("_ZN2nn2os15GetCurrentFiberEv")(tmp);
    return tmp.x[0];
}

// Guest fiber objects and stacks
alignas(16) uint8_t g_fiber_a_obj[128];
alignas(16) uint8_t g_fiber_b_obj[128];
alignas(16) uint8_t g_fiber_c_obj[128];
alignas(16) uint8_t g_stack_a[64 * 1024];
alignas(16) uint8_t g_stack_b[64 * 1024];
alignas(16) uint8_t g_stack_c[64 * 1024];

const uint64_t kEntryCase1A = 0x4000100100ull;
const uint64_t kEntryCase2A = 0x4000100200ull;
const uint64_t kEntryCase2B = 0x4000100210ull;
const uint64_t kEntryCase3A = 0x4000100300ull;
const uint64_t kEntryCase3B = 0x4000100310ull;
const uint64_t kEntryCase4C = 0x4000100400ull;

const uint64_t kBufRoot1 = 0x5010000100ull;
const uint64_t kBufRoot2 = 0x5010000200ull;
const uint64_t kBufFiberA = 0x5010000300ull;

bool g_case3_fiber_a_caught = false;
bool g_case4_fiber_c_ran = false;

void entry_case1_a(nx::CPU& c) {
    assert(get_current_fiber() == reinterpret_cast<uint64_t>(g_fiber_a_obj));
    c.unwind_exc = kBufRoot1;
    c.unwind_val = 7;
    c.unwinding = 2;
}

void entry_case2_b(nx::CPU& c) {
    assert(get_current_fiber() == reinterpret_cast<uint64_t>(g_fiber_b_obj));
    c.unwind_exc = kBufRoot2;
    c.unwind_val = 42;
    c.unwinding = 2;
}

void entry_case2_a(nx::CPU& c) {
    assert(get_current_fiber() == reinterpret_cast<uint64_t>(g_fiber_a_obj));
    switch_to_fiber(c, reinterpret_cast<uint64_t>(g_fiber_b_obj));
    // Fiber A does not have a matching setjmp frame: propagate unwinding out of Fiber A to Root.
    assert(c.unwinding == 2);
    assert(c.unwind_exc == kBufRoot2);
    assert(c.unwind_val == 42);
}

void entry_case3_b(nx::CPU& c) {
    assert(get_current_fiber() == reinterpret_cast<uint64_t>(g_fiber_b_obj));
    c.unwind_exc = kBufFiberA;
    c.unwind_val = 3;
    c.unwinding = 2;
}

void entry_case3_a(nx::CPU& c) {
    assert(get_current_fiber() == reinterpret_cast<uint64_t>(g_fiber_a_obj));
    nx::JmpState js{};
    c.x[0] = kBufFiberA;
    c.x[19] = 0x3333444455556666ull;
    c.x[31] = 0x6A00AA0000ull;
    c.v[8].u64[0] = 0x4010000000000000ull;
    js.save(c);
    c.x[0] = 0;
L_SITE_A:;
    if (uint32_t(c.x[0]) == 0) {
        c.x[19] = 0xDEAD;
        c.x[31] = 0xBEEF;
        c.v[8].u64[0] = 0;
        switch_to_fiber(c, reinterpret_cast<uint64_t>(g_fiber_b_obj));
        if (c.unwinding == 2 && js.buf == c.unwind_exc) {
            c.unwinding = 0;
            js.restore(c);
            c.x[0] = c.unwind_val;
            goto L_SITE_A;
        }
        assert(false && "expected Fiber A to catch longjmp from Fiber B");
    }
    assert(c.x[0] == 3);
    assert(c.x[19] == 0x3333444455556666ull);
    assert(c.x[31] == 0x6A00AA0000ull);
    assert(c.v[8].u64[0] == 0x4010000000000000ull);
    g_case3_fiber_a_caught = true;
    // Finish normally returning to Root (x[0] == 0).
    c.x[0] = 0;
}

void entry_case4_c(nx::CPU& c) {
    assert(get_current_fiber() == reinterpret_cast<uint64_t>(g_fiber_c_obj));
    assert(c.unwinding == 0);
    g_case4_fiber_c_ran = true;
    c.x[0] = 0;
}

void run_case1() {
    const uint64_t fa = reinterpret_cast<uint64_t>(g_fiber_a_obj);
    init_fiber(fa, kEntryCase1A, 0, g_stack_a, sizeof(g_stack_a));

    nx::CPU c{};
    nx::JmpState js{};
    c.x[0] = kBufRoot1;
    c.x[19] = 0x1111222233334444ull;
    c.x[31] = 0x6A00FFE000ull;
    c.v[8].u64[0] = 0x3FF0000000000000ull;
    js.save(c);
    c.x[0] = 0;
L_SITE_1:;
    if (uint32_t(c.x[0]) == 0) {
        c.x[19] = 0xBAD0;
        c.x[31] = 0xBAD1;
        c.v[8].u64[0] = 0;
        switch_to_fiber(c, fa);
        if (c.unwinding == 2 && js.buf == c.unwind_exc) {
            c.unwinding = 0;
            js.restore(c);
            c.x[0] = c.unwind_val;
            goto L_SITE_1;
        }
        assert(false && "Case 1: expected longjmp from Fiber A to Root");
    }
    assert(c.x[0] == 7);
    assert(c.x[19] == 0x1111222233334444ull);
    assert(c.x[31] == 0x6A00FFE000ull);
    assert(c.v[8].u64[0] == 0x3FF0000000000000ull);
    assert(c.unwinding == 0);
    assert(fiber_status(fa) == 4);
    assert(get_current_fiber() == 0);
    finalize_fiber(fa);
    std::printf("fiber_longjmp_test: Case 1 (Root -> A -> longjmp Root) passed\n");
}

void run_case2() {
    const uint64_t fa = reinterpret_cast<uint64_t>(g_fiber_a_obj);
    const uint64_t fb = reinterpret_cast<uint64_t>(g_fiber_b_obj);
    init_fiber(fa, kEntryCase2A, 0, g_stack_a, sizeof(g_stack_a));
    init_fiber(fb, kEntryCase2B, 0, g_stack_b, sizeof(g_stack_b));

    nx::CPU c{};
    nx::JmpState js{};
    c.x[0] = kBufRoot2;
    c.x[19] = 0xAAAABBBBCCCCDDDDull;
    c.x[31] = 0x6A00FFD000ull;
    c.v[8].u64[0] = 0x400921FB54442D18ull;
    js.save(c);
    c.x[0] = 0;
L_SITE_2:;
    if (uint32_t(c.x[0]) == 0) {
        c.x[19] = 0xDEAD;
        c.x[31] = 0xBEEF;
        c.v[8].u64[0] = 0;
        switch_to_fiber(c, fa);
        if (c.unwinding == 2 && js.buf == c.unwind_exc) {
            c.unwinding = 0;
            js.restore(c);
            c.x[0] = c.unwind_val;
            goto L_SITE_2;
        }
        assert(false && "Case 2: expected longjmp from Fiber B -> A -> Root");
    }
    assert(c.x[0] == 42);
    assert(c.x[19] == 0xAAAABBBBCCCCDDDDull);
    assert(c.x[31] == 0x6A00FFD000ull);
    assert(c.v[8].u64[0] == 0x400921FB54442D18ull);
    assert(c.unwinding == 0);
    assert(fiber_status(fa) == 4);
    assert(fiber_status(fb) == 4);
    assert(get_current_fiber() == 0);
    finalize_fiber(fb);
    finalize_fiber(fa);
    std::printf("fiber_longjmp_test: Case 2 (Root -> A -> B -> longjmp Root) passed\n");
}

void run_case3() {
    g_case3_fiber_a_caught = false;
    const uint64_t fa = reinterpret_cast<uint64_t>(g_fiber_a_obj);
    const uint64_t fb = reinterpret_cast<uint64_t>(g_fiber_b_obj);
    init_fiber(fa, kEntryCase3A, 0, g_stack_a, sizeof(g_stack_a));
    init_fiber(fb, kEntryCase3B, 0, g_stack_b, sizeof(g_stack_b));

    nx::CPU c{};
    switch_to_fiber(c, fa);
    assert(c.unwinding == 0);
    assert(g_case3_fiber_a_caught);
    assert(fiber_status(fa) == 4);
    assert(fiber_status(fb) == 4);
    assert(get_current_fiber() == 0);
    finalize_fiber(fb);
    finalize_fiber(fa);
    std::printf("fiber_longjmp_test: Case 3 (Root -> A(setjmp) -> B -> longjmp A) passed\n");
}

void run_case4() {
    g_case4_fiber_c_ran = false;
    const uint64_t fc = reinterpret_cast<uint64_t>(g_fiber_c_obj);
    init_fiber(fc, kEntryCase4C, 0, g_stack_c, sizeof(g_stack_c));

    nx::CPU c{};
    switch_to_fiber(c, fc);
    assert(c.unwinding == 0);
    assert(g_case4_fiber_c_ran);
    assert(fiber_status(fc) == 4);
    assert(get_current_fiber() == 0);
    finalize_fiber(fc);
    std::printf("fiber_longjmp_test: Case 4 (clean state after cross-fiber longjmp) passed\n");
}

}  // namespace

namespace nx {

HleRegistrar::HleRegistrar(const char* name, HleFn fn) {
    hle_registry()[name] = fn;
}

CPU& current_cpu() {
    return g_root_cpu;
}

void call(CPU& c, uint64_t addr) {
    auto it = entry_registry().find(addr);
    assert(it != entry_registry().end() && "unknown fake entry");
    it->second(c);
}

void log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    std::putchar('\n');
    va_end(ap);
}

[[noreturn]] void fatal(const char* fmt, ...) {
    std::fputs("FATAL in fiber_longjmp_test: ", stderr);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    std::abort();
}

std::string describe(uint64_t addr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)addr);
    return buf;
}

void backtrace(CPU&) {}
void unimpl(CPU&, uint64_t, const char*) { std::abort(); }
void svc(CPU&, uint32_t, uint64_t) {}
uint64_t mrs(CPU&, uint32_t) { return 0; }
void msr(CPU&, uint32_t, uint64_t) {}
void trace_sp(CPU&, uint64_t) {}

}  // namespace nx

int main() {
    entry_registry()[kEntryCase1A] = entry_case1_a;
    entry_registry()[kEntryCase2A] = entry_case2_a;
    entry_registry()[kEntryCase2B] = entry_case2_b;
    entry_registry()[kEntryCase3A] = entry_case3_a;
    entry_registry()[kEntryCase3B] = entry_case3_b;
    entry_registry()[kEntryCase4C] = entry_case4_c;

    run_case1();
    run_case2();
    run_case3();
    run_case4();
    std::printf("fiber_longjmp_test: all 4 checks passed\n");
    return 0;
}
