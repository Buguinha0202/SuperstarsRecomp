// Lock-free-ish asynchronous log queue so render/present threads never stall on
// synchronous disk I/O or std::fflush(). The queue lock is only held for pointer
// swaps/pushes; sink and flush callbacks run exclusively on the background writer
// thread (except in sync mode or best-effort non-blocking crash mode).
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace nx {

class AsyncLogger {
public:
    using SinkFn = std::function<void(const std::string&)>;
    using FlushFn = std::function<void()>;
    using InitFn = std::function<void()>;

    AsyncLogger(SinkFn sink, FlushFn flush, InitFn on_thread_start = nullptr, size_t max_queue = 8192)
        : sink_(std::move(sink)),
          flush_(std::move(flush)),
          on_thread_start_(std::move(on_thread_start)),
          max_queue_(max_queue ? max_queue : 1) {}

    ~AsyncLogger() { shutdown(); }

    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    void push(std::string line) {
        if (sync_mode_.load(std::memory_order_acquire)) {
            write_direct(line);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            if (!started_ && !stop_) {
                started_ = true;
                worker_ = std::thread([this] { worker_loop(); });
            }
            if (queue_.size() < max_queue_) {
                queue_.push_back(std::move(line));
                ++enqueued_seq_;
            } else {
                ++dropped_;
            }
        }
        cv_.notify_one();
    }

    bool flush(uint32_t timeout_ms = 2000) {
        if (sync_mode_.load(std::memory_order_acquire)) {
            if (crash_mode_.load(std::memory_order_relaxed)) {
                std::unique_lock<std::mutex> ilk(io_mu_, std::try_to_lock);
                if (ilk.owns_lock() && flush_) flush_();
                return ilk.owns_lock();
            }
            std::lock_guard<std::mutex> ilk(io_mu_);
            if (flush_) flush_();
            return true;
        }
        std::unique_lock<std::mutex> lk(q_mu_);
        if (!started_) return true;
        const uint64_t target = enqueued_seq_;
        if (flushed_seq_ >= target && queue_.empty()) return true;
        flush_requested_ = true;
        cv_.notify_one();
        return flush_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                  [&] { return flushed_seq_ >= target || !started_; });
    }

    void enter_crash_mode() {
        crash_mode_.store(true, std::memory_order_release);
        sync_mode_.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> qlk(q_mu_, std::try_to_lock);
        std::unique_lock<std::mutex> ilk(io_mu_, std::try_to_lock);
        if (!qlk.owns_lock() || !ilk.owns_lock()) return;
        std::deque<std::string> batch;
        batch.swap(queue_);
        const uint64_t dropped = dropped_;
        dropped_ = 0;
        const uint64_t seq = enqueued_seq_;
        if (sink_) {
            for (const std::string& line : batch) sink_(line);
            if (dropped > 0) sink_("[log] dropped " + std::to_string(dropped) + " lines while output was busy");
        }
        if (flush_) flush_();
        if (seq > flushed_seq_) flushed_seq_ = seq;
    }

    void set_sync_mode(bool on) {
        if (on) {
            flush(2000);
            sync_mode_.store(true, std::memory_order_release);
        } else if (!crash_mode_.load(std::memory_order_acquire)) {
            sync_mode_.store(false, std::memory_order_release);
        }
    }

    void shutdown() {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            if (!started_) return;
            stop_ = true;
            flush_requested_ = true;
            to_join = std::move(worker_);
        }
        cv_.notify_all();
        if (to_join.joinable()) to_join.join();
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            started_ = false;
        }
        flush_cv_.notify_all();
    }

private:
    void write_direct(const std::string& line) {
        if (crash_mode_.load(std::memory_order_relaxed)) {
            std::unique_lock<std::mutex> ilk(io_mu_, std::try_to_lock);
            if (!ilk.owns_lock()) return;
            if (sink_) sink_(line);
            if (flush_) flush_();
            return;
        }
        std::lock_guard<std::mutex> ilk(io_mu_);
        if (sink_) sink_(line);
        if (flush_) flush_();
    }

    void worker_loop() {
        if (on_thread_start_) on_thread_start_();
        for (;;) {
            std::deque<std::string> batch;
            uint64_t batch_seq = 0;
            uint64_t dropped = 0;
            bool want_flush = false;
            bool exiting = false;
            {
                std::unique_lock<std::mutex> lk(q_mu_);
                cv_.wait(lk, [&] { return !queue_.empty() || stop_ || flush_requested_; });
                batch.swap(queue_);
                batch_seq = enqueued_seq_;
                dropped = dropped_;
                dropped_ = 0;
                want_flush = flush_requested_;
                flush_requested_ = false;
                exiting = stop_ && batch.empty();
            }
            if (!batch.empty() || dropped > 0 || want_flush) {
                {
                    std::lock_guard<std::mutex> ilk(io_mu_);
                    if (sink_) {
                        for (const std::string& line : batch) sink_(line);
                        if (dropped > 0)
                            sink_("[log] dropped " + std::to_string(dropped) + " lines while output was busy");
                    }
                    if (flush_) flush_();
                }
                {
                    std::lock_guard<std::mutex> lk(q_mu_);
                    if (batch_seq > flushed_seq_) flushed_seq_ = batch_seq;
                }
                flush_cv_.notify_all();
            }
            if (exiting) break;
        }
    }

    SinkFn sink_;
    FlushFn flush_;
    InitFn on_thread_start_;
    size_t max_queue_;

    std::mutex q_mu_;
    std::condition_variable cv_;
    std::condition_variable flush_cv_;
    std::mutex io_mu_;
    std::deque<std::string> queue_;
    uint64_t enqueued_seq_{0};
    uint64_t flushed_seq_{0};
    uint64_t dropped_{0};
    bool started_{false};
    bool stop_{false};
    bool flush_requested_{false};
    std::atomic<bool> sync_mode_{false};
    std::atomic<bool> crash_mode_{false};
    std::thread worker_;
};

}  // namespace nx
