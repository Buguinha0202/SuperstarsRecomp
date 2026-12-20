#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kTestHeapMax = 0x180000000ull;  // 6 GiB reserve
constexpr uint64_t kTestHeapLogical = 0xC9400000ull;  // ~3.14 GiB (MPS nninitStartup request)
constexpr uint64_t kChunk = 64ull * 1024;
constexpr size_t kChunks = size_t(kTestHeapMax / kChunk);
constexpr size_t kWords = (kChunks + 63) / 64;

std::atomic<uint64_t> g_bitmap[kWords]{};
std::atomic<uint64_t> g_base{0};
std::atomic<uint64_t> g_limit{0};
std::atomic<uint64_t> g_committed{0};
SRWLOCK g_lock = SRWLOCK_INIT;

bool chunk_get(size_t ch) { return (g_bitmap[ch >> 6].load(std::memory_order_acquire) & (1ull << (ch & 63))) != 0; }
void chunk_set(size_t ch) { g_bitmap[ch >> 6].fetch_or(1ull << (ch & 63), std::memory_order_release); }
void chunk_clear(size_t ch) { g_bitmap[ch >> 6].fetch_and(~(1ull << (ch & 63)), std::memory_order_release); }

uint64_t private_bytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
        return 0;
    return uint64_t(pmc.PrivateUsage);
}

LONG WINAPI veh_handler(EXCEPTION_POINTERS* e) {
    auto* r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t fault = uint64_t(r->ExceptionInformation[1]);
    const uint64_t base = g_base.load(std::memory_order_acquire);
    const uint64_t limit = g_limit.load(std::memory_order_acquire);
    if (limit == 0 || fault < base) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t off = fault - base;
    if (off >= limit || off >= kTestHeapMax) return EXCEPTION_CONTINUE_SEARCH;
    const size_t ch = size_t(off / kChunk);
    AcquireSRWLockExclusive(&g_lock);
    const uint64_t cur_limit = g_limit.load(std::memory_order_acquire);
    if (off >= cur_limit) {
        ReleaseSRWLockExclusive(&g_lock);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (chunk_get(ch)) {
        MEMORY_BASIC_INFORMATION mbi{};
        const bool ok = VirtualQuery(reinterpret_cast<void*>(fault), &mbi, sizeof mbi) != 0 &&
                        mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0;
        ReleaseSRWLockExclusive(&g_lock);
        return ok ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }
    const uint64_t c_start = uint64_t(ch) * kChunk;
    const uint64_t c_end = std::min<uint64_t>(c_start + kChunk, cur_limit);
    const uint64_t c_size = (c_end - c_start + 0xFFFull) & ~0xFFFull;
    if (VirtualAlloc(reinterpret_cast<void*>(base + c_start), SIZE_T(c_size), MEM_COMMIT, PAGE_READWRITE) != nullptr) {
        chunk_set(ch);
        g_committed.fetch_add(c_size, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_lock);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return EXCEPTION_CONTINUE_SEARCH;
}

bool test_set_heap_size(uint64_t base, uint64_t old_size, uint64_t new_size) {
    AcquireSRWLockExclusive(&g_lock);
    g_base.store(base, std::memory_order_release);
    g_limit.store(new_size, std::memory_order_release);
    if (new_size < old_size) {
        const uint64_t decommit_from = (new_size + 0xFFFull) & ~0xFFFull;
        if (decommit_from < old_size) {
            VirtualFree(reinterpret_cast<void*>(base + decommit_from), SIZE_T(old_size - decommit_from), MEM_DECOMMIT);
        }
        const size_t first_ch = size_t(new_size / kChunk);
        const size_t end_ch = std::min<size_t>(kChunks, size_t((old_size + kChunk - 1) / kChunk));
        uint64_t released = 0;
        for (size_t ch = first_ch; ch < end_ch; ++ch) {
            if (chunk_get(ch)) {
                const uint64_t c_start = uint64_t(ch) * kChunk;
                const uint64_t c_end = std::min<uint64_t>(c_start + kChunk, old_size);
                released += (c_end - c_start + 0xFFFull) & ~0xFFFull;
                chunk_clear(ch);
            }
        }
        uint64_t cur = g_committed.load(std::memory_order_relaxed);
        g_committed.store(released >= cur ? 0 : cur - released, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return true;
}

bool test_ensure_committed(uint64_t addr, uint64_t size) {
    const uint64_t base = g_base.load(std::memory_order_acquire);
    const uint64_t limit = g_limit.load(std::memory_order_acquire);
    if (!size || !limit) return true;
    const uint64_t end = addr + size;
    if (end <= base || addr >= base + limit) return true;
    const uint64_t lo = std::max(addr, base) - base;
    const uint64_t hi = std::min(end, base + limit) - base;
    const size_t first_ch = size_t(lo / kChunk);
    const size_t last_ch = size_t((hi - 1) / kChunk);
    AcquireSRWLockExclusive(&g_lock);
    for (size_t ch = first_ch; ch <= last_ch; ++ch) {
        if (chunk_get(ch)) continue;
        const uint64_t c_start = uint64_t(ch) * kChunk;
        const uint64_t c_end = std::min<uint64_t>(c_start + kChunk, limit);
        const uint64_t c_size = (c_end - c_start + 0xFFFull) & ~0xFFFull;
        if (!VirtualAlloc(reinterpret_cast<void*>(base + c_start), SIZE_T(c_size), MEM_COMMIT, PAGE_READWRITE)) {
            ReleaseSRWLockExclusive(&g_lock);
            return false;
        }
        chunk_set(ch);
        g_committed.fetch_add(c_size, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return true;
}

#if defined(_MSC_VER)
__declspec(noinline) bool access_should_fault(uint64_t addr) {
    __try {
        volatile uint64_t v = *reinterpret_cast<volatile uint64_t*>(addr);
        (void)v;
        return false;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return true;
    }
}
#else
bool access_should_fault(uint64_t addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    return VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi) != 0 && mbi.State == MEM_RESERVE;
}
#endif

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("0. starting...\n");
    void* mem = VirtualAlloc(nullptr, SIZE_T(kTestHeapMax), MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
    assert(mem != nullptr);
    const uint64_t base = reinterpret_cast<uint64_t>(mem);
    void* veh = AddVectoredExceptionHandler(1, veh_handler);
    assert(veh != nullptr);

    // 1. Reserve/logical 3.14 GiB heap without charging 3.14 GiB commit.
    const uint64_t before = private_bytes();
    assert(test_set_heap_size(base, 0, kTestHeapLogical));
    const uint64_t after = private_bytes();
    assert(after < before + (64ull << 20));
    std::printf("1. logical 3.14 GiB heap ok (private delta = %llu KiB)\n",
                (unsigned long long)((after > before ? after - before : 0) / 1024));

    // 2. Concurrent multi-thread faults on the exact same 64 KiB chunk.
    constexpr uint64_t kSharedOff = 0x40000000ull;  // 1 GiB
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([base, t] {
            auto* p = reinterpret_cast<volatile uint64_t*>(base + kSharedOff + uint64_t(t) * 64);
            *p = 0xABCD0000ull + uint64_t(t);
            assert(*p == 0xABCD0000ull + uint64_t(t));
        });
    }
    for (auto& th : threads) th.join();
    std::printf("2. concurrent same-chunk VEH faults ok\n");

    // 3. ensure_heap_committed before kernel ReadFile into untouched page.
    HANDLE rpipe = nullptr, wpipe = nullptr;
    assert(CreatePipe(&rpipe, &wpipe, nullptr, 4096));
    const char payload[] = "DEMAND_COMMIT_KERNEL_IO_OK";
    DWORD written = 0;
    assert(WriteFile(wpipe, payload, sizeof payload, &written, nullptr) && written == sizeof payload);
    const uint64_t io_addr = base + 0x80000000ull;  // 2 GiB, never touched
    assert(test_ensure_committed(io_addr, sizeof payload));
    DWORD read = 0;
    assert(ReadFile(rpipe, reinterpret_cast<void*>(io_addr), sizeof payload, &read, nullptr));
    assert(read == sizeof payload);
    assert(std::memcmp(reinterpret_cast<const void*>(io_addr), payload, sizeof payload) == 0);
    CloseHandle(rpipe);
    CloseHandle(wpipe);
    std::printf("3. ensure_heap_committed + ReadFile ok\n");

    // 4. ResetWriteWatch / GetWriteWatch on sparse MEM_WRITE_WATCH heap.
    const uint64_t ww_addr = base + 0x90000000ull;
    const SIZE_T ww_size = 256 * 1024;
    UINT reset_rc = ResetWriteWatch(reinterpret_cast<void*>(ww_addr), ww_size);
    std::printf("   ResetWriteWatch on uncommitted sparse range returned %u\n", reset_rc);
    if (reset_rc != 0) {
        assert(test_ensure_committed(ww_addr, ww_size));
        assert(ResetWriteWatch(reinterpret_cast<void*>(ww_addr), ww_size) == 0);
    }
    *reinterpret_cast<volatile uint32_t*>(ww_addr + 0x2000) = 0x12345678u;
    void* dirty_pages[16]{};
    ULONG_PTR count = 16;
    DWORD gran = 4096;
    UINT get_rc = GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(ww_addr), ww_size, dirty_pages, &count,
                                &gran);
    std::printf("   GetWriteWatch returned %u (dirty_count=%llu)\n", get_rc, (unsigned long long)count);
    assert(get_rc == 0 && count >= 1);
    std::printf("4. write-watch detection ok\n");

    // 5. Shrink decommit tail and growing back yields zero-filled pages.
    const uint64_t tail_addr = base + 0x60000000ull;
    std::printf("5a. touching tail...\n");
    *reinterpret_cast<volatile uint64_t*>(tail_addr) = 0x55AA55AA55AA55AAull;
    assert(*reinterpret_cast<volatile uint64_t*>(tail_addr) == 0x55AA55AA55AA55AAull);
    std::printf("5b. shrinking...\n");
    assert(test_set_heap_size(base, kTestHeapLogical, 64ull << 20));
    std::printf("5c. checking fault on tail...\n");
    MEMORY_BASIC_INFORMATION mbi{};
    assert(VirtualQuery(reinterpret_cast<void*>(tail_addr), &mbi, sizeof mbi) != 0);
    std::printf("   tail mbi.State = 0x%lx (MEM_RESERVE=0x2000)\n", (unsigned long)mbi.State);
    assert(mbi.State == MEM_RESERVE);
    assert(access_should_fault(tail_addr));
    std::printf("5d. regrowing...\n");
    assert(test_set_heap_size(base, 64ull << 20, kTestHeapLogical));
    assert(*reinterpret_cast<volatile uint64_t*>(tail_addr) == 0ull);
    std::printf("5. shrink decommit + regrow zero-fill ok\n");

    // 6. Access beyond logical heap limit still faults.
    assert(access_should_fault(base + kTestHeapLogical + 0x10000));
    std::printf("6. out-of-bounds guard ok\n");

    RemoveVectoredExceptionHandler(veh);
    VirtualFree(mem, 0, MEM_RELEASE);
    return 0;
}
#else
int main() { return 0; }
#endif
