#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kTlsSize = 0x1000;
constexpr uint64_t kBlockSize = 0x4000;

std::atomic<uint64_t> g_backing_allocs{0};

uint64_t fake_kernel_alloc(uint64_t size) {
    g_backing_allocs.fetch_add(1, std::memory_order_relaxed);
    void* p = std::calloc(1, size);
    assert(p != nullptr);
    return reinterpret_cast<uint64_t>(p);
}

struct TlsSlot {
    uint64_t tls;
    uint64_t block;
};

struct TlsPool {
    std::mutex lock;
    std::vector<TlsSlot> free_slots;
};

TlsPool& tls_pool() {
    static TlsPool* pool = new TlsPool();
    return *pool;
}

TlsSlot alloc_tls_slot() {
    TlsSlot slot{};
    {
        auto& pool = tls_pool();
        std::lock_guard lk(pool.lock);
        if (!pool.free_slots.empty()) {
            slot = pool.free_slots.back();
            pool.free_slots.pop_back();
        }
    }
    if (slot.tls && slot.block) {
        std::memset(reinterpret_cast<void*>(slot.tls), 0, kTlsSize);
        std::memset(reinterpret_cast<void*>(slot.block), 0, kBlockSize);
        return slot;
    }
    slot.tls = fake_kernel_alloc(kTlsSize);
    slot.block = fake_kernel_alloc(kBlockSize);
    return slot;
}

void free_tls_slot(uint64_t tls, uint64_t block) {
    if (!tls || !block) return;
    auto& pool = tls_pool();
    std::lock_guard lk(pool.lock);
    pool.free_slots.push_back({tls, block});
}

struct FakeKThread {
    uint64_t tls = 0;
    uint64_t tls_block = 0;
    explicit FakeKThread(TlsSlot s) : tls(s.tls), tls_block(s.block) {}
    ~FakeKThread() { free_tls_slot(tls, tls_block); }
};

void reset_pool() {
    auto& pool = tls_pool();
    std::lock_guard lk(pool.lock);
    for (auto& s : pool.free_slots) {
        std::free(reinterpret_cast<void*>(s.tls));
        std::free(reinterpret_cast<void*>(s.block));
    }
    pool.free_slots.clear();
    g_backing_allocs.store(0, std::memory_order_relaxed);
}

bool is_all_zero(uint64_t addr, size_t n) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(addr);
    for (size_t i = 0; i < n; ++i) {
        if (bytes[i] != 0) return false;
    }
    return true;
}

}  // namespace

int main() {
    // 1. Sequential recycling: 20,000 threads should reuse 1 slot (2 backing allocs).
    reset_pool();
    {
        for (int i = 0; i < 20000; ++i) {
            auto t = std::make_shared<FakeKThread>(alloc_tls_slot());
            assert(t->tls && t->tls_block);
        }
        assert(g_backing_allocs.load() == 2);
        std::printf("[PASS] Sequential 20,000 threads reused 1 TLS slot (backing allocs=%llu)\n",
                    (unsigned long long)g_backing_allocs.load());
    }

    // 2. Recycled memory must be zeroed.
    reset_pool();
    {
        uint64_t first_tls = 0, first_block = 0;
        {
            auto t = std::make_shared<FakeKThread>(alloc_tls_slot());
            first_tls = t->tls;
            first_block = t->tls_block;
            std::memset(reinterpret_cast<void*>(t->tls), 0xA5, kTlsSize);
            std::memset(reinterpret_cast<void*>(t->tls_block), 0x5A, kBlockSize);
        }
        {
            auto t = std::make_shared<FakeKThread>(alloc_tls_slot());
            assert(t->tls == first_tls);
            assert(t->tls_block == first_block);
            assert(is_all_zero(t->tls, kTlsSize));
            assert(is_all_zero(t->tls_block, kBlockSize));
        }
        std::printf("[PASS] Recycled TLS page and static block are zeroed\n");
    }

    // 3. Concurrent 8-thread stress: 8 x 2,000 = 16,000 thread lifecycles, <= 8 slots (<= 16 backing allocs).
    reset_pool();
    {
        std::vector<std::thread> workers;
        for (int w = 0; w < 8; ++w) {
            workers.emplace_back([w] {
                const uint8_t tag = uint8_t(0x11 + w);
                for (int i = 0; i < 2000; ++i) {
                    auto t = std::make_shared<FakeKThread>(alloc_tls_slot());
                    assert(is_all_zero(t->tls, 64));
                    assert(is_all_zero(t->tls_block, 64));
                    std::memset(reinterpret_cast<void*>(t->tls), tag, 64);
                    std::memset(reinterpret_cast<void*>(t->tls_block), tag, 64);
                    for (int k = 0; k < 64; ++k) {
                        assert(reinterpret_cast<uint8_t*>(t->tls)[k] == tag);
                        assert(reinterpret_cast<uint8_t*>(t->tls_block)[k] == tag);
                    }
                }
            });
        }
        for (auto& th : workers) th.join();
        assert(g_backing_allocs.load() <= 16);
        std::printf("[PASS] Concurrent 8x2000 stress (backing allocs=%llu <= 16)\n",
                    (unsigned long long)g_backing_allocs.load());
    }

    // 4. g_all pruning keeps weak_ptr vector bounded to live threads.
    reset_pool();
    {
        std::vector<std::weak_ptr<FakeKThread>> all;
        std::vector<std::shared_ptr<FakeKThread>> pinned;
        pinned.push_back(std::make_shared<FakeKThread>(alloc_tls_slot()));
        all.push_back(pinned.back());
        for (int i = 0; i < 5000; ++i) {
            auto t = std::make_shared<FakeKThread>(alloc_tls_slot());
            all.erase(std::remove_if(all.begin(), all.end(),
                                     [](const std::weak_ptr<FakeKThread>& w) { return w.expired(); }),
                      all.end());
            all.push_back(t);
        }
        // 1 pinned live thread + at most 1 weak_ptr from the final iteration (expired after scope exit).
        assert(all.size() == 2);
        assert(!all[0].expired());
        assert(all[1].expired());
        std::printf("[PASS] g_all pruning bounded to live threads (size=%zu, 1 live + 1 last-expired)\n", all.size());
    }

    reset_pool();
    std::printf("ALL KERNEL TLS RECYCLE TESTS PASSED\n");
    return 0;
}
