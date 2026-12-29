#include <cassert>
#include <cstdio>
#include <unordered_map>
#include <vector>

#include "mps_guards.h"

namespace {

uint32_t encode_adrp(uint32_t rd, uint64_t pc, uint64_t target_page) {
    int64_t delta = (int64_t(target_page) - int64_t(pc & ~0xFFFull)) >> 12;
    uint32_t immlo = uint32_t(delta & 0x3) << 29;
    uint32_t immhi = uint32_t((delta >> 2) & 0x7FFFF) << 5;
    return 0x90000000u | immlo | immhi | (rd & 0x1Fu);
}

uint32_t encode_ldr_u64(uint32_t rt, uint32_t rn, uint32_t byte_off) {
    return 0xF9400000u | ((byte_off / 8) << 10) | ((rn & 0x1Fu) << 5) | (rt & 0x1Fu);
}

uint32_t encode_bl(uint64_t pc, uint64_t target) {
    int64_t imm26 = (int64_t(target) - int64_t(pc)) / 4;
    return 0x94000000u | (uint32_t(imm26) & 0x03FFFFFFu);
}

uint32_t encode_bne(uint64_t pc, uint64_t target) {
    int64_t imm19 = (int64_t(target) - int64_t(pc)) / 4;
    return 0x54000001u | ((uint32_t(imm19) & 0x7FFFFu) << 5);
}

}  // namespace

int main() {
    constexpr uint64_t kBase = 0x4000000000ull;
    constexpr uint64_t kCtor = 0x4faa4;
    constexpr uint64_t kRun = 0x4fbb8;
    constexpr uint64_t kYield = 0x12fe98;
    constexpr uint64_t kGotAddr = kBase + 0x158c0d0;
    constexpr uint64_t kVtableBase = kBase + 0x14a5900;

    std::unordered_map<uint64_t, uint32_t> insns;
    // Ctor: adrp x8, #page ; ldr x8, [x8, #0xd0] ; add x8, x8, #0x10 ; str x8, [x20]
    insns[kCtor + 0x00] = encode_adrp(8, kBase + kCtor, kBase + 0x158c000);
    insns[kCtor + 0x04] = encode_ldr_u64(8, 8, 0xd0);
    insns[kCtor + 0x08] = 0x91004108u;  // add x8, x8, #0x10
    insns[kCtor + 0x0c] = 0xf9000288u;  // str x8, [x20]

    // Run: ldr w8, [x0, #0x10] ; cmp w8, #1 ; b.eq +0x14 ; bl yield ; ldr w8, [x19, #0x10] ; cmp w8, #1 ; b.ne -0xc
    insns[kRun + 0x00] = 0xb9401008u;
    insns[kRun + 0x04] = 0x7100051fu;
    insns[kRun + 0x08] = 0x540000a0u;
    insns[kRun + 0x0c] = encode_bl(kRun + 0x0c, kYield);
    insns[kRun + 0x10] = 0xb9401268u;
    insns[kRun + 0x14] = 0x7100051fu;
    insns[kRun + 0x18] = encode_bne(kRun + 0x18, kRun + 0x0c);

    std::unordered_map<uint64_t, uint64_t> mem;
    mem[kGotAddr] = kVtableBase;
    mem[kVtableBase + 0x10 + 0x18] = kBase + kRun;

    const auto m = nx::mps_guards::scan_connect_internet_fiber(
        kBase, kCtor, 0x0, 0x200000,
        [&](uint64_t off) {
            auto it = insns.find(off);
            return it == insns.end() ? 0u : it->second;
        },
        [&](uint64_t addr) {
            auto it = mem.find(addr);
            return it == mem.end() ? 0ull : it->second;
        });

    assert(m.found);
    assert(m.run_off == kRun);
    assert(m.yield_off == kYield);
    std::puts("[PASS] scan_connect_internet_fiber matches ctor -> vtable -> Run -> yield");

    // Verify fiber state protocol: waits until state == 1, then sets connected = 0 and state = 2.
    struct FakeFiber {
        uint8_t pad[0x10]{};
        uint32_t state = 0;
        uint8_t connected = 1;
    } fiber{};

    nx::CPU cpu{};
    cpu.x[0] = reinterpret_cast<uint64_t>(&fiber);
    int yields = 0;
    int blocked_calls = 0;
    nx::mps_guards::run_connect_internet_guard(
        cpu, 0xDEADBEEF,
        [](uint64_t a) { return *reinterpret_cast<uint32_t*>(a); },
        [](uint64_t a, uint8_t v) { *reinterpret_cast<uint8_t*>(a) = v; },
        [](uint64_t a, uint32_t v) { *reinterpret_cast<uint32_t*>(a) = v; },
        [&](nx::CPU&, uint64_t target) {
            assert(target == 0xDEADBEEF);
            if (++yields == 3) fiber.state = 1;
        },
        [&] { ++blocked_calls; });

    assert(yields == 3);
    assert(fiber.connected == 0);
    assert(fiber.state == 2);
    assert(blocked_calls == 1);
    std::puts("[PASS] run_connect_internet_guard follows 0 -> 1 -> 2 protocol cleanly");

    // Verify already-done state=2 never loops forever.
    fiber.state = 2;
    fiber.connected = 1;
    yields = 0;
    blocked_calls = 0;
    nx::mps_guards::run_connect_internet_guard(
        cpu, 0xDEADBEEF,
        [](uint64_t a) { return *reinterpret_cast<uint32_t*>(a); },
        [](uint64_t a, uint8_t v) { *reinterpret_cast<uint8_t*>(a) = v; },
        [](uint64_t a, uint32_t v) { *reinterpret_cast<uint32_t*>(a) = v; },
        [&](nx::CPU&, uint64_t) { ++yields; },
        [&] { ++blocked_calls; },
        16);
    assert(yields == 16);
    assert(fiber.connected == 0);
    assert(fiber.state == 2);
    assert(blocked_calls == 1);
    std::puts("[PASS] run_connect_internet_guard bounded when state != 1");

    std::puts("ALL CONNECT INTERNET GUARD TESTS PASSED");
    return 0;
}
