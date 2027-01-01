#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

// Mirror of nx::nvn::GplPrepDedup and the dedup decision inside gpl_program_job().
struct GplPrepDedup {
    std::unordered_set<std::string> pre;
    std::unordered_set<std::string> fs;
    uint64_t skipped_pre = 0;
    uint64_t skipped_fs = 0;
};

struct DedupDecision {
    bool has_job = false;
    bool need_pre = false;
    bool need_fs = false;
    bool skipped_all = false;
};

DedupDecision decide_gpl_job(const std::string& pre_key, const std::string& fs_key,
                              GplPrepDedup* dedup) {
    DedupDecision d;
    d.need_pre = !dedup || dedup->pre.insert(pre_key).second;
    d.need_fs = !dedup || dedup->fs.insert(fs_key).second;
    if (dedup) {
        if (!d.need_pre) dedup->skipped_pre++;
        if (!d.need_fs) dedup->skipped_fs++;
    }
    if (!d.need_pre && !d.need_fs) {
        d.skipped_all = true;
        return d;
    }
    d.has_job = true;
    return d;
}

// Mirror of nvn_pipeline_async.cpp Pool + bounded run_parallel().
struct Pool {
    std::mutex lock;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    bool stop = false;
    std::vector<std::thread> workers;

    explicit Pool(unsigned n) {
        for (unsigned i = 0; i < n; i++) {
            workers.emplace_back([this] {
                for (;;) {
                    std::function<void()> job;
                    {
                        std::unique_lock l(lock);
                        cv.wait(l, [&] { return stop || !queue.empty(); });
                        if (stop && queue.empty()) return;
                        job = std::move(queue.front());
                        queue.pop_front();
                    }
                    job();
                }
            });
        }
    }

    ~Pool() {
        {
            std::lock_guard l(lock);
            stop = true;
        }
        cv.notify_all();
        for (auto& t : workers) t.join();
    }

    void push(std::function<void()> job) {
        {
            std::lock_guard l(lock);
            queue.push_back(std::move(job));
        }
        cv.notify_one();
    }
};

void run_parallel(Pool& pool, std::vector<std::function<void()>>& jobs,
                  const std::function<void()>& tick, unsigned max_workers) {
    if (jobs.empty()) return;
    if (max_workers == 1) {
        for (auto& job : jobs) {
            job();
            if (tick) tick();
        }
        return;
    }
    struct Count {
        std::mutex lock;
        std::condition_variable cv;
        size_t left = 0;
        std::atomic<size_t> next{0};
    } count;
    if (max_workers == 0) {
        count.left = jobs.size();
        for (auto& job : jobs) {
            pool.push([&count, &job] {
                job();
                std::lock_guard l(count.lock);
                if (--count.left == 0) count.cv.notify_all();
            });
        }
    } else {
        const size_t workers = std::min<size_t>(max_workers, jobs.size());
        count.left = workers;
        for (size_t w = 0; w < workers; w++) {
            pool.push([&count, &jobs] {
                for (;;) {
                    const size_t idx = count.next.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= jobs.size()) break;
                    jobs[idx]();
                }
                std::lock_guard l(count.lock);
                if (--count.left == 0) count.cv.notify_all();
            });
        }
    }
    std::unique_lock l(count.lock);
    if (!tick) {
        count.cv.wait(l, [&] { return count.left == 0; });
        return;
    }
    while (!count.cv.wait_for(l, std::chrono::milliseconds(16), [&] { return count.left == 0; })) {
        l.unlock();
        tick();
        l.lock();
    }
}

void test_gpl_dedup() {
    GplPrepDedup dedup;

    // 1. Both new -> compile both.
    auto d1 = decide_gpl_job("vsA", "fs1", &dedup);
    assert(d1.has_job && d1.need_pre && d1.need_fs && !d1.skipped_all);
    assert(dedup.skipped_pre == 0 && dedup.skipped_fs == 0);

    // 2. Shared VS, new FS -> compile only FS.
    auto d2 = decide_gpl_job("vsA", "fs2", &dedup);
    assert(d2.has_job && !d2.need_pre && d2.need_fs && !d2.skipped_all);
    assert(dedup.skipped_pre == 1 && dedup.skipped_fs == 0);

    // 3. New VS, shared FS -> compile only VS.
    auto d3 = decide_gpl_job("vsB", "fs1", &dedup);
    assert(d3.has_job && d3.need_pre && !d3.need_fs && !d3.skipped_all);
    assert(dedup.skipped_pre == 1 && dedup.skipped_fs == 1);

    // 4. Both already seen (even in a new pair) -> skip entire job.
    auto d4 = decide_gpl_job("vsB", "fs2", &dedup);
    assert(!d4.has_job && !d4.need_pre && !d4.need_fs && d4.skipped_all);
    assert(dedup.skipped_pre == 2 && dedup.skipped_fs == 2);

    // 5. No dedup pointer -> always compile both.
    auto d5 = decide_gpl_job("vsB", "fs2", nullptr);
    assert(d5.has_job && d5.need_pre && d5.need_fs && !d5.skipped_all);

    std::printf("PASS: test_gpl_dedup\n");
}

void test_bounded_run_parallel() {
    Pool pool(8);

    // Empty jobs must return cleanly.
    std::vector<std::function<void()>> empty;
    run_parallel(pool, empty, {}, 4);

    for (unsigned cap : {1u, 2u, 4u, 0u}) {
        constexpr size_t kJobs = 64;
        std::atomic<unsigned> in_flight{0};
        std::atomic<unsigned> peak{0};
        std::vector<std::atomic<int>> ran(kJobs);
        for (auto& r : ran) r.store(0, std::memory_order_relaxed);
        std::vector<std::function<void()>> jobs;
        jobs.reserve(kJobs);

        for (size_t i = 0; i < kJobs; i++) {
            jobs.push_back([i, &in_flight, &peak, &ran] {
                const unsigned cur = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
                unsigned prev = peak.load(std::memory_order_relaxed);
                while (cur > prev && !peak.compare_exchange_weak(prev, cur, std::memory_order_relaxed)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                ran[i].fetch_add(1, std::memory_order_relaxed);
                in_flight.fetch_sub(1, std::memory_order_acq_rel);
            });
        }

        std::atomic<int> ticks{0};
        run_parallel(pool, jobs, [&] { ticks.fetch_add(1, std::memory_order_relaxed); }, cap);

        for (size_t i = 0; i < kJobs; i++) {
            assert(ran[i].load() == 1);
        }
        assert(in_flight.load() == 0);
        if (cap > 0) {
            assert(peak.load() <= cap);
        } else {
            assert(peak.load() >= 1 && peak.load() <= 8);
        }
        std::printf("PASS: test_bounded_run_parallel (cap=%u, peak=%u, ticks=%d)\n",
                    cap, peak.load(), ticks.load());
    }
}

void test_batch_spirv_and_module_cleanup() {
    struct FakeInfo {
        std::vector<uint32_t> spirv;
    };
    std::vector<FakeInfo> infos(16);
    std::set<uint32_t> batch_stage_indices;
    std::vector<int> fake_modules;
    uint64_t flush_count = 0;
    uint64_t destroyed_modules = 0;

    for (uint32_t step = 0; step < 16; step++) {
        const uint32_t idx = step % 4;
        if (infos[idx].spirv.empty()) {
            infos[idx].spirv.assign(256, idx + step);  // reload on demand
        }
        batch_stage_indices.insert(idx);
        fake_modules.push_back(int(idx));

        if ((++flush_count & 7u) == 0u) {
            destroyed_modules += fake_modules.size();
            fake_modules.clear();
            for (uint32_t s : batch_stage_indices) {
                infos[s].spirv.clear();
                infos[s].spirv.shrink_to_fit();
            }
            batch_stage_indices.clear();
            for (const auto& info : infos) assert(info.spirv.empty());
        }
    }

    assert(destroyed_modules == 16);
    assert(fake_modules.empty());
    assert(batch_stage_indices.empty());
    std::printf("PASS: test_batch_spirv_and_module_cleanup\n");
}

void test_bounded_run_parallel_o2_stress() {
    Pool pool(8);
    constexpr size_t kJobs = 64;
    constexpr int kBatches = 50;
    for (unsigned cap : {4u, 6u}) {
        std::atomic<int> ticks{0};
        for (int b = 0; b < kBatches; b++) {
            std::vector<std::atomic<int>> ran(kJobs);
            for (auto& r : ran) r.store(0);
            std::vector<std::function<void()>> jobs;
            jobs.reserve(kJobs);
            for (size_t i = 0; i < kJobs; i++) {
                jobs.push_back([i, &ran] {
                    std::this_thread::yield();
                    ran[i].fetch_add(1, std::memory_order_relaxed);
                });
            }
            run_parallel(pool, jobs, [&] { ticks.fetch_add(1, std::memory_order_relaxed); }, cap);
            for (size_t i = 0; i < kJobs; i++) assert(ran[i].load() == 1);
        }
        std::printf("PASS: test_bounded_run_parallel_o2_stress (cap=%u, batches=%d, ticks=%d)\n",
                    cap, kBatches, ticks.load());
    }
}

}  // namespace

int main() {
    test_gpl_dedup();
    test_bounded_run_parallel();
    test_bounded_run_parallel_o2_stress();
    test_batch_spirv_and_module_cleanup();
    std::printf("ALL PASS\n");
    return 0;
}
