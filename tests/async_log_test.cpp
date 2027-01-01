#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "async_log.h"

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void test_non_blocking_and_batched_flush() {
    std::mutex mu;
    std::vector<std::string> out;
    std::atomic<int> flushes{0};

    nx::AsyncLogger logger(
        [&](const std::string& line) {
            std::lock_guard<std::mutex> lk(mu);
            out.push_back(line);
        },
        [&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            flushes.fetch_add(1, std::memory_order_relaxed);
        },
        nullptr, 8192);

    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 50; ++i) logger.push("line_" + std::to_string(i));
    const auto push_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    check(push_ms < 15, "50 pushes under slow flush must complete in < 15 ms");
    check(logger.flush(5000), "flush() must succeed within timeout");

    std::lock_guard<std::mutex> lk(mu);
    check(out.size() == 50, "all 50 lines must be delivered");
    bool ordered = out.size() == 50;
    for (size_t i = 0; i < out.size() && ordered; ++i) {
        if (out[i] != "line_" + std::to_string(i)) ordered = false;
    }
    check(ordered, "lines must arrive in FIFO order");
    check(flushes.load() > 0 && flushes.load() < 50, "flushes must be batched (< 50)");
    logger.shutdown();
}

void test_overflow_drops_gracefully() {
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool release_sink = false;
    std::atomic<bool> sink_entered{false};

    std::mutex out_mu;
    std::vector<std::string> out;

    nx::AsyncLogger logger(
        [&](const std::string& line) {
            if (!sink_entered.exchange(true, std::memory_order_release)) {
                std::unique_lock<std::mutex> lk(gate_mu);
                gate_cv.wait(lk, [&] { return release_sink; });
            }
            std::lock_guard<std::mutex> lk(out_mu);
            out.push_back(line);
        },
        [] {},
        nullptr, 4);

    logger.push("first");
    const auto wait_start = std::chrono::steady_clock::now();
    while (!sink_entered.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() - wait_start > std::chrono::seconds(2)) break;
        std::this_thread::yield();
    }
    check(sink_entered.load(std::memory_order_acquire), "worker must enter sink on first line");

    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) logger.push("overflow_" + std::to_string(i));
    const auto push_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    check(push_ms < 50, "overflow pushes must not block");

    {
        std::lock_guard<std::mutex> lk(gate_mu);
        release_sink = true;
    }
    gate_cv.notify_all();

    check(logger.flush(5000), "flush() after overflow must complete");

    bool saw_dropped = false;
    {
        std::lock_guard<std::mutex> lk(out_mu);
        for (const std::string& s : out) {
            if (s.find("[log] dropped ") != std::string::npos) saw_dropped = true;
        }
    }
    check(saw_dropped, "dropped-line notice must be emitted after overflow");
    logger.shutdown();
}

void test_crash_mode_no_deadlock_and_free_drain() {
    // Part A: sink blocked on worker thread -> enter_crash_mode() and push() must return without deadlock.
    {
        std::mutex gate_mu;
        std::condition_variable gate_cv;
        bool release_sink = false;
        std::atomic<bool> sink_entered{false};

        nx::AsyncLogger logger(
            [&](const std::string&) {
                if (!sink_entered.exchange(true, std::memory_order_release)) {
                    std::unique_lock<std::mutex> lk(gate_mu);
                    gate_cv.wait(lk, [&] { return release_sink; });
                }
            },
            [] {},
            nullptr, 64);

        logger.push("block_me");
        const auto wait_start = std::chrono::steady_clock::now();
        while (!sink_entered.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() - wait_start > std::chrono::seconds(2)) break;
            std::this_thread::yield();
        }
        check(sink_entered.load(std::memory_order_acquire), "crash test worker must enter blocked sink");

        const auto t0 = std::chrono::steady_clock::now();
        logger.enter_crash_mode();
        logger.push("during_crash_while_blocked");
        logger.flush(100);
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        check(elapsed_ms < 50, "crash mode must not deadlock when I/O lock is held");

        {
            std::lock_guard<std::mutex> lk(gate_mu);
            release_sink = true;
        }
        gate_cv.notify_all();
        logger.shutdown();
    }

    // Part B: I/O free -> enter_crash_mode() drains queued lines and writes subsequent pushes synchronously.
    {
        std::vector<std::string> out;
        std::atomic<int> flushes{0};
        nx::AsyncLogger logger(
            [&](const std::string& line) { out.push_back(line); },
            [&] { flushes.fetch_add(1, std::memory_order_relaxed); },
            nullptr, 64);
        logger.set_sync_mode(false);
        logger.enter_crash_mode();
        logger.push("crash_line_1");
        check(out.size() == 1 && out[0] == "crash_line_1", "crash mode must write synchronously when I/O is free");
        check(flushes.load() >= 1, "crash mode must flush synchronously when I/O is free");
        logger.shutdown();
    }
}

void test_sync_mode() {
    std::vector<std::string> out;
    int flushes = 0;
    nx::AsyncLogger logger(
        [&](const std::string& line) { out.push_back(line); },
        [&] { ++flushes; },
        nullptr, 64);
    logger.set_sync_mode(true);
    logger.push("sync_a");
    logger.push("sync_b");
    check(out.size() == 2 && out[0] == "sync_a" && out[1] == "sync_b", "sync mode must write immediately in order");
    check(flushes == 2, "sync mode must flush each line immediately");
    logger.shutdown();
}

}  // namespace

int main() {
    test_non_blocking_and_batched_flush();
    test_overflow_drops_gracefully();
    test_crash_mode_no_deadlock_and_free_drain();
    test_sync_mode();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("ALL PASS\n");
    return 0;
}
