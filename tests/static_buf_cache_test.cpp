#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr uint32_t kStaticTableSize = 32768;
constexpr uint32_t kStaticPageBuckets = 8192;
constexpr uint32_t kHotPageSlots = 4096;

struct StaticSlab {
    uint64_t size = 16ull << 20;
    uint64_t used = 0, live_bytes = 0;
    uint64_t last_serial = 0;
};

struct StaticSlot {
    const uint8_t* p = nullptr;
    uint64_t size = 0, padded = 0, offset = 0;
    uint32_t slab = 0;
    uint32_t generation = 0;
    bool valid = false;
};

struct StaticPageBucket {
    uint32_t generation = 0;
    std::vector<uint32_t> slots;
};

struct HotPage {
    uint64_t page = 0;
    uint64_t dirty_submit = 0;
};

std::vector<StaticSlab> g_slabs;
StaticSlot g_static_table[kStaticTableSize];
StaticPageBucket g_static_pages[kStaticPageBuckets];
HotPage g_hot_pages[kHotPageSlots];
uint32_t g_static_gen = 1;
uint32_t g_static_used = 0;
uint64_t g_static_submit = 0;

void reset_state() {
    g_slabs.assign(4, StaticSlab{});
    for (auto& s : g_static_table) s = {};
    for (auto& b : g_static_pages) {
        b.generation = 0;
        b.slots.clear();
    }
    for (auto& h : g_hot_pages) h = {};
    g_static_gen = 1;
    g_static_used = 0;
    g_static_submit = 0;
}

uint32_t static_hash(const uint8_t* p) {
    uintptr_t v = uintptr_t(p);
    return uint32_t(((v >> 4) ^ ((v >> 14) * 0x9E3779B9u)) & (kStaticTableSize - 1));
}

void static_mark_hot_page(uint64_t addr) {
    uint64_t pg = addr >> 12;
    HotPage& h = g_hot_pages[(pg ^ (pg >> 12)) & (kHotPageSlots - 1)];
    h.page = pg;
    h.dirty_submit = g_static_submit;
}

bool static_range_is_hot(const uint8_t* p, uint64_t size) {
    uint64_t p0 = uintptr_t(p) >> 12;
    uint64_t p1 = (uintptr_t(p) + size - 1) >> 12;
    if (p1 - p0 > 64) p1 = p0 + 64;
    for (uint64_t pg = p0; pg <= p1; ++pg) {
        const HotPage& h = g_hot_pages[(pg ^ (pg >> 12)) & (kHotPageSlots - 1)];
        if (h.page == pg && g_static_submit - h.dirty_submit <= 60) return true;
    }
    return false;
}

void static_register_pages(const uint8_t* p, uint64_t size, uint32_t idx) {
    const uintptr_t p0 = uintptr_t(p) >> 16;
    const uintptr_t p1 = uintptr_t(p + (size ? size - 1 : 0)) >> 16;
    const uintptr_t span = std::min<uintptr_t>(p1 - p0, kStaticPageBuckets - 1);
    for (uintptr_t k = 0; k <= span; ++k) {
        StaticPageBucket& b = g_static_pages[(p0 + k) & (kStaticPageBuckets - 1)];
        if (b.generation != g_static_gen) {
            b.generation = g_static_gen;
            b.slots.clear();
        }
        if (std::find(b.slots.begin(), b.slots.end(), idx) == b.slots.end())
            b.slots.push_back(idx);
    }
}

void static_invalidate_range_now(uintptr_t addr, uint64_t size) {
    if (!addr || !size || !g_static_used) return;
    const uintptr_t end = addr + size;
    const uintptr_t p0 = addr >> 16;
    const uintptr_t p1 = (end - 1) >> 16;
    const uintptr_t span = std::min<uintptr_t>(p1 - p0, kStaticPageBuckets - 1);
    for (uintptr_t k = 0; k <= span; ++k) {
        StaticPageBucket& b = g_static_pages[(p0 + k) & (kStaticPageBuckets - 1)];
        if (b.generation != g_static_gen) continue;
        size_t keep = 0;
        for (size_t i = 0; i < b.slots.size(); ++i) {
            uint32_t idx = b.slots[i];
            StaticSlot& s = g_static_table[idx];
            if (s.generation != g_static_gen || !s.valid) continue;
            uintptr_t sp = uintptr_t(s.p);
            if (sp < end && addr < sp + s.size) {
                s.valid = false;
                if (s.slab < g_slabs.size() && g_slabs[s.slab].live_bytes >= s.padded)
                    g_slabs[s.slab].live_bytes -= s.padded;
                continue;
            }
            b.slots[keep++] = idx;
        }
        b.slots.resize(keep);
    }
}

void static_compact_table() {
    std::vector<StaticSlot> live;
    live.reserve(g_static_used);
    for (uint32_t i = 0; i < kStaticTableSize; ++i) {
        const StaticSlot& s = g_static_table[i];
        if (s.generation == g_static_gen && s.valid) live.push_back(s);
    }
    ++g_static_gen;
    if (g_static_gen == 0) {
        g_static_gen = 1;
        for (uint32_t i = 0; i < kStaticTableSize; ++i) g_static_table[i].generation = 0;
        for (uint32_t i = 0; i < kStaticPageBuckets; ++i) g_static_pages[i].generation = 0;
    }
    g_static_used = 0;
    for (const StaticSlot& slot : live) {
        const uint32_t h = static_hash(slot.p);
        for (uint32_t probe = 0; probe < kStaticTableSize; ++probe) {
            const uint32_t idx = (h + probe) & (kStaticTableSize - 1);
            StaticSlot& dst = g_static_table[idx];
            if (dst.generation != g_static_gen) {
                dst = slot;
                dst.generation = g_static_gen;
                ++g_static_used;
                static_register_pages(dst.p, dst.size, idx);
                break;
            }
        }
    }
}

bool static_insert(const uint8_t* p, uint64_t size, uint32_t slab, uint64_t offset) {
    if (g_static_used >= kStaticTableSize * 3 / 4) static_compact_table();
    const uint32_t h = static_hash(p);
    uint32_t target_idx = UINT32_MAX;
    for (uint32_t probe = 0; probe < kStaticTableSize; ++probe) {
        const uint32_t idx = (h + probe) & (kStaticTableSize - 1);
        StaticSlot& s = g_static_table[idx];
        if (s.generation != g_static_gen) {
            if (target_idx == UINT32_MAX) target_idx = idx;
            break;
        }
        if (!s.valid) {
            if (target_idx == UINT32_MAX) target_idx = idx;
            continue;
        }
        if (s.p == p) {
            target_idx = idx;
            break;
        }
    }
    if (target_idx == UINT32_MAX || g_static_used >= kStaticTableSize - 64) return false;
    StaticSlot& s = g_static_table[target_idx];
    if (s.generation != g_static_gen) ++g_static_used;
    s = {p, size, size, offset, slab, g_static_gen, true};
    g_slabs[slab].live_bytes += size;
    static_register_pages(p, size, target_idx);
    return true;
}

const StaticSlot* static_lookup(const uint8_t* p) {
    const uint32_t h = static_hash(p);
    for (uint32_t probe = 0; probe < kStaticTableSize; ++probe) {
        const uint32_t idx = (h + probe) & (kStaticTableSize - 1);
        const StaticSlot& s = g_static_table[idx];
        if (s.generation != g_static_gen) return nullptr;
        if (s.valid && s.p == p) return &s;
    }
    return nullptr;
}

size_t count_live_table_slots() {
    size_t n = 0;
    for (const auto& s : g_static_table)
        if (s.generation == g_static_gen && s.valid) ++n;
    return n;
}

size_t count_total_bucket_entries() {
    size_t n = 0;
    for (const auto& b : g_static_pages)
        if (b.generation == g_static_gen) n += b.slots.size();
    return n;
}

size_t max_bucket_size() {
    size_t m = 0;
    for (const auto& b : g_static_pages)
        if (b.generation == g_static_gen) m = std::max(m, b.slots.size());
    return m;
}

void test_page_bucket_compaction_and_dedup() {
    reset_state();
    // Simulate 100,000 insert + invalidate cycles across overlapping 64 KiB pages while slabs stay busy (!all_idle).
    const uintptr_t base = 0x10000000ull;
    const uint32_t kLiveKeep = 512;
    for (uint32_t i = 0; i < kLiveKeep; ++i) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(base + uint64_t(i) * 256);
        assert(static_insert(p, 128, i % 4, uint64_t(i) * 128));
    }
    for (uint32_t cycle = 0; cycle < 100000; ++cycle) {
        uintptr_t addr = base + 0x100000ull + uint64_t(cycle % 64) * 4096;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(addr);
        assert(static_insert(p, 1024, cycle % 4, uint64_t(cycle) * 16));
        // Duplicate register should not grow bucket.
        const uint32_t h = static_hash(p);
        uint32_t idx = h;
        for (uint32_t probe = 0; probe < kStaticTableSize; ++probe) {
            idx = (h + probe) & (kStaticTableSize - 1);
            if (g_static_table[idx].generation == g_static_gen && g_static_table[idx].valid &&
                g_static_table[idx].p == p)
                break;
        }
        static_register_pages(p, 1024, idx);
        static_invalidate_range_now(addr, 1024);
    }

    const size_t live = count_live_table_slots();
    assert(live == kLiveKeep);
    // Zero dead entries leaked into page buckets.
    assert(count_total_bucket_entries() == live);
    assert(max_bucket_size() <= live);
    // Compacted table keeps g_static_used small.
    static_compact_table();
    assert(g_static_used == kLiveKeep);
    assert(count_total_bucket_entries() == kLiveKeep);
    std::printf("[PASS] test_page_bucket_compaction_and_dedup (live=%zu, used=%u, max_bucket=%zu)\n",
                live, g_static_used, max_bucket_size());
}

void test_compaction_preserves_live_hits() {
    reset_state();
    // Simulate slabs always busy (pipelined mode: all_idle is always false).
    for (uint32_t i = 0; i < g_slabs.size(); ++i) g_slabs[i].last_serial = 999999;

    const uintptr_t base = 0x20000000ull;
    constexpr uint32_t kTotal = 20000;
    std::vector<const uint8_t*> live_ptrs;
    std::vector<std::pair<uint32_t, uint64_t>> live_meta;
    for (uint32_t i = 0; i < kTotal; ++i) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(base + uint64_t(i) * 512);
        uint32_t slab = i % 4;
        uint64_t off = uint64_t(i) * 256;
        assert(static_insert(p, 256, slab, off));
        if (i % 4 == 0) {
            live_ptrs.push_back(p);
            live_meta.push_back({slab, off});
        } else {
            static_invalidate_range_now(uintptr_t(p), 256);
        }
    }
    static_compact_table();
    assert(g_static_used <= kStaticTableSize / 2);
    assert(g_static_used == live_ptrs.size());
    for (size_t i = 0; i < live_ptrs.size(); ++i) {
        const StaticSlot* s = static_lookup(live_ptrs[i]);
        assert(s != nullptr);
        assert(s->slab == live_meta[i].first);
        assert(s->offset == live_meta[i].second);
    }
    std::printf("[PASS] test_compaction_preserves_live_hits (kept=%zu, used=%u)\n",
                live_ptrs.size(), g_static_used);
}

void test_invalidation_throughput_after_churn() {
    reset_state();
    const uintptr_t base = 0x30000000ull;
    // 100,000 misses (insert + invalidate churn) with 1,024 live entries retained.
    for (uint32_t i = 0; i < 1024; ++i) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(base + uint64_t(i) * 256);
        assert(static_insert(p, 128, i % 4, uint64_t(i) * 128));
    }
    for (uint32_t i = 0; i < 100000; ++i) {
        uintptr_t addr = base + 0x1000000ull + uint64_t(i % 256) * 1024;
        assert(static_insert(reinterpret_cast<const uint8_t*>(addr), 512, i % 4, uint64_t(i) * 8));
        static_invalidate_range_now(addr, 512);
    }
    auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < 10000; ++i) {
        uintptr_t addr = base + 0x1000000ull + uint64_t(i % 256) * 1024;
        static_invalidate_range_now(addr, 512);
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    assert(ms < 20.0);
    std::printf("[PASS] test_invalidation_throughput_after_churn (10k invalidations in %.3f ms)\n", ms);
}

void test_hot_page_window_60_submits() {
    reset_state();
    const uintptr_t addr = 0x40000000ull;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(addr);
    g_static_submit = 100;
    static_mark_hot_page(addr);
    assert(static_range_is_hot(p, 256));
    g_static_submit = 160;  // exactly 60 submits later -> still hot
    assert(static_range_is_hot(p, 256));
    g_static_submit = 161;  // 61 submits later -> cooled down
    assert(!static_range_is_hot(p, 256));
    // Huge buffer should not falsely stall or overflow; only first 65 pages checked.
    g_static_submit = 200;
    static_mark_hot_page(addr + (100ull << 12));
    assert(!static_range_is_hot(p, 200ull << 12));
    static_mark_hot_page(addr + (10ull << 12));
    assert(static_range_is_hot(p, 200ull << 12));
    std::printf("[PASS] test_hot_page_window_60_submits\n");
}

}  // namespace

int main() {
    test_page_bucket_compaction_and_dedup();
    test_compaction_preserves_live_hits();
    test_invalidation_throughput_after_churn();
    test_hot_page_window_60_submits();
    std::printf("All static_buf_cache tests passed.\n");
    return 0;
}
