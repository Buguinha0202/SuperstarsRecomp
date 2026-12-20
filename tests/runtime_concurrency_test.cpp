#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

// ---- 1. svc_wait_for_address DecrementAndWaitIfLessThan (CAS + timeout == 0) ----

uint32_t load32(uint32_t* a) { return __atomic_load_n(a, __ATOMIC_SEQ_CST); }
bool cas32(uint32_t* a, uint32_t expected, uint32_t desired) {
    return __atomic_compare_exchange_n(a, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

uint32_t dec_and_wait_if_lt(uint32_t* addr, int32_t value, int64_t timeout) {
    int32_t cur = int32_t(load32(addr));
    for (;;) {
        if (!(cur < value)) return 0xFA01;
        if (timeout == 0) return 0xEA01;
        if (cas32(addr, uint32_t(cur), uint32_t(cur - 1))) break;
        cur = int32_t(load32(addr));
    }
    return 0;
}

void test_wait_for_address_cas() {
    uint32_t word = 5;
    // timeout == 0 with cur < value must return 0xEA01 WITHOUT decrementing.
    assert(dec_and_wait_if_lt(&word, 10, 0) == 0xEA01);
    assert(word == 5);
    // cur >= value must return 0xFA01 WITHOUT decrementing.
    assert(dec_and_wait_if_lt(&word, 5, -1) == 0xFA01);
    assert(word == 5);
    assert(dec_and_wait_if_lt(&word, 3, 0) == 0xFA01);
    assert(word == 5);

    // Multi-thread stress: 4 threads doing CAS decrements vs 4 threads doing fetch_add.
    constexpr int kIters = 50000;
    std::atomic<int32_t> counter{100000};
    uint32_t* raw = reinterpret_cast<uint32_t*>(&counter);
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            for (int k = 0; k < kIters; ++k) {
                uint32_t rc = dec_and_wait_if_lt(raw, 0x70000000, -1);
                assert(rc == 0);
            }
        });
        threads.emplace_back([&] {
            for (int k = 0; k < kIters; ++k) {
                counter.fetch_add(1, std::memory_order_seq_cst);
            }
        });
    }
    for (auto& t : threads) t.join();
    assert(counter.load(std::memory_order_seq_cst) == 100000);
    std::printf("[PASS] test_wait_for_address_cas\n");
}

// ---- 2. Lock-free FastSlot publish/reclaim with deferred grace queue ----

struct FakeSlot {
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t text_size = 0;
    const uint64_t* table = nullptr;
};

struct DeadEntry {
    const FakeSlot* slot = nullptr;
    uint64_t* table = nullptr;
};

void test_fast_slot_rcu() {
    constexpr size_t kMaxSlots = 64;
    constexpr size_t kGrace = 8;
    std::atomic<const FakeSlot*> slots[kMaxSlots]{};
    std::atomic<size_t> count{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0};
    std::atomic<bool> failed{false};

    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&] {
            uint64_t local_reads = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                const size_t n = count.load(std::memory_order_acquire);
                for (size_t k = 0; k < n; ++k) {
                    const FakeSlot* s = slots[k].load(std::memory_order_acquire);
                    if (!s) continue;
                    const uint64_t tag = s->table[0];
                    if (tag != s->base || s->size != 0x2000 || s->text_size != 0x1000) {
                        failed.store(true, std::memory_order_release);
                        return;
                    }
                    ++local_reads;
                }
            }
            reads.fetch_add(local_reads, std::memory_order_relaxed);
        });
    }

    std::vector<DeadEntry> dead;
    constexpr int kCycles = 2000;
    for (int c = 1; c <= kCycles; ++c) {
        const size_t idx = size_t(c % 16);
        // Reclaim existing slot first (mirrors reclaim_retired_nro_locked).
        if (const FakeSlot* prev = slots[idx].exchange(nullptr, std::memory_order_release)) {
            dead.push_back({prev, const_cast<uint64_t*>(prev->table)});
            while (dead.size() > kGrace) {
                DeadEntry old = dead.front();
                dead.erase(dead.begin());
                delete old.slot;
                delete[] old.table;
            }
        }
        auto* tbl = new uint64_t[16];
        const uint64_t base = 0x4008000000ull + uint64_t(c) * 0x10000ull;
        for (int i = 0; i < 16; ++i) tbl[i] = base;
        auto* fs = new FakeSlot{base, 0x2000, 0x1000, tbl};
        slots[idx].store(fs, std::memory_order_release);
        size_t cur_n = count.load(std::memory_order_relaxed);
        if (idx >= cur_n) count.store(idx + 1, std::memory_order_release);
    }

    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    // Cleanup remaining live and retired slots after readers stop.
    for (size_t k = 0; k < kMaxSlots; ++k) {
        if (const FakeSlot* s = slots[k].exchange(nullptr, std::memory_order_relaxed)) {
            delete[] s->table;
            delete s;
        }
    }
    for (auto& d : dead) {
        delete d.slot;
        delete[] d.table;
    }

    assert(!failed.load(std::memory_order_acquire));
    std::printf("[PASS] test_fast_slot_rcu (reads=%llu)\n", static_cast<unsigned long long>(reads.load()));
}

// ---- 3. Monotonic advance_flushed_seq ----

void advance_seq(std::atomic<uint64_t>& flushed, uint64_t target) {
    uint64_t cur = flushed.load(std::memory_order_relaxed);
    while (cur < target && !flushed.compare_exchange_weak(cur, target, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

void test_monotonic_flushed_seq() {
    std::atomic<uint64_t> flushed{0};
    // SyncWait(10) advances only to 10 (does not skip concurrent submit 11).
    advance_seq(flushed, 10);
    assert(flushed.load() == 10);
    // Late present_seq 7 must NOT regress flushed seq.
    advance_seq(flushed, 7);
    assert(flushed.load() == 10);
    // Concurrent submit 11 still requires flush.
    assert(11 > flushed.load(std::memory_order_acquire));
    advance_seq(flushed, 11);
    assert(flushed.load() == 11);

    // Multi-thread monotonic stress.
    flushed.store(0);
    std::vector<std::thread> threads;
    for (uint64_t tid = 0; tid < 8; ++tid) {
        threads.emplace_back([&, tid] {
            for (uint64_t k = 1; k <= 50000; ++k) {
                uint64_t prev = flushed.load(std::memory_order_acquire);
                advance_seq(flushed, (k * 8) + tid);
                uint64_t after = flushed.load(std::memory_order_acquire);
                assert(after >= prev);
            }
        });
    }
    for (auto& t : threads) t.join();
    assert(flushed.load() == 50000 * 8 + 7);
    std::printf("[PASS] test_monotonic_flushed_seq\n");
}

// ---- 4. Windows VirtualQuery heap-peek guard ----

#if defined(_WIN32)
bool safe_peek_64(uint64_t p, uint64_t out[8]) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(p), &mbi, sizeof mbi) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kReadable) == 0) return false;
    const uint64_t region_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + uint64_t(mbi.RegionSize);
    if (p + 64 > region_end) return false;
    std::memcpy(out, reinterpret_cast<const void*>(p), 64);
    return true;
}

void test_win_heap_peek_guard() {
    constexpr SIZE_T kTotal = 128 * 1024;
    constexpr SIZE_T kCommit = 64 * 1024;
    uint8_t* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, kTotal, MEM_RESERVE, PAGE_NOACCESS));
    assert(base != nullptr);
    void* committed = VirtualAlloc(base, kCommit, MEM_COMMIT, PAGE_READWRITE);
    assert(committed == base);

    uint64_t pattern[8] = {
        0x1122334455667788ull, 0x0102030405060708ull, 0xdeadbeefcafebabeull, 0x000000502a48c400ull,
        0x6b4beb6886071ca1ull, 0x6b49eb6893cfbaa1ull, 0xfeedface12345678ull, 0x0000000000000001ull,
    };
    std::memcpy(base, pattern, sizeof pattern);

    uint64_t out[8]{};
    // Valid committed address.
    assert(safe_peek_64(reinterpret_cast<uint64_t>(base), out));
    assert(std::memcmp(out, pattern, sizeof pattern) == 0);

    // Uncommitted MEM_RESERVE page must be rejected without faulting or committing.
    const uint64_t reserved_addr = reinterpret_cast<uint64_t>(base + kCommit);
    assert(!safe_peek_64(reserved_addr, out));
    MEMORY_BASIC_INFORMATION mbi{};
    assert(VirtualQuery(reinterpret_cast<const void*>(reserved_addr), &mbi, sizeof mbi) != 0);
    assert(mbi.State == MEM_RESERVE);

    // Address 32 bytes before end of committed region (64-byte read crosses into MEM_RESERVE) must be rejected.
    assert(!safe_peek_64(reinterpret_cast<uint64_t>(base + kCommit - 32), out));

    // Exact last valid 64-byte window inside committed region must succeed.
    assert(safe_peek_64(reinterpret_cast<uint64_t>(base + kCommit - 64), out));

    VirtualFree(base, 0, MEM_RELEASE);
    std::printf("[PASS] test_win_heap_peek_guard\n");
}
#endif

}  // namespace

int main() {
    test_wait_for_address_cas();
    test_fast_slot_rcu();
    test_monotonic_flushed_seq();
#if defined(_WIN32)
    test_win_heap_peek_guard();
#endif
    std::printf("ALL runtime_concurrency_test checks passed.\n");
    return 0;
}
