#ifdef NDEBUG
#undef NDEBUG
#endif
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "mps_guards.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kNop = 0xD503201Fu;
constexpr uint32_t kRet = 0xD65F03C0u;

uint32_t encode_bl(uint64_t pc_off, uint64_t target_off) {
    const int64_t diff = int64_t(target_off) - int64_t(pc_off);
    assert((diff & 3) == 0);
    const int64_t imm26 = diff >> 2;
    assert(imm26 >= -(1ll << 25) && imm26 < (1ll << 25));
    return 0x94000000u | (uint32_t(imm26) & 0x03FFFFFFu);
}

uint32_t encode_add_imm12(uint32_t rd, uint32_t rn, uint32_t imm12) {
    return 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

uint32_t encode_cmp_w_imm12(uint32_t rn, uint32_t imm12) {
    return 0x7100001Fu | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5);
}

uint32_t encode_tbz_w0(int32_t imm14) {
    assert(imm14 >= -(1 << 13) && imm14 < (1 << 13));
    return 0x36000000u | (uint32_t(imm14 & 0x3FFFu) << 5);
}

void stub_fn_a(nx::CPU&) {}
void stub_fn_b(nx::CPU&) {}
void stub_fn_c(nx::CPU&) {}
void stub_fn_d(nx::CPU&) {}
void stub_fn_e(nx::CPU&) {}
void stub_fn_f(nx::CPU&) {}
void stub_wrapper(nx::CPU&) {}

struct SyntheticImage {
    static constexpr uint64_t kTextStart = 0x20;
    static constexpr uint64_t kTextEnd = 0x400;
    static constexpr uint64_t kPopOff = 0x40;
    static constexpr uint64_t kPrepOff = 0x50;
    static constexpr uint64_t kOpenOff = 0x60;
    static constexpr uint64_t kReadyOff = 0x70;
    static constexpr uint64_t kFinishOff = 0x80;
    static constexpr uint64_t kFnOff = 0x100;

    std::vector<uint32_t> insns;
    std::vector<nx::Fn> table;

    SyntheticImage() : insns(kTextEnd / 4, kNop), table(kTextEnd / 4, nullptr) {
        table[kPopOff >> 2] = stub_fn_a;
        table[kPrepOff >> 2] = stub_fn_b;
        table[kOpenOff >> 2] = stub_fn_c;
        table[kReadyOff >> 2] = stub_fn_d;
        table[kFinishOff >> 2] = stub_fn_e;
        table[kFnOff >> 2] = stub_fn_f;
    }

    void emit(uint64_t off, uint32_t insn) { insns[off >> 2] = insn; }

    nx::mps_guards::AsyncReaderMatch scan() const {
        return nx::mps_guards::scan_async_reader(
            kTextStart, kTextEnd,
            [&](uint64_t off) { return insns[off >> 2]; },
            [&](uint64_t off) { return off < kTextEnd && table[off >> 2] != nullptr; });
    }
};

void emit_canonical_async_reader(SyntheticImage& img, uint64_t fn_off = SyntheticImage::kFnOff, int32_t tbz_imm14 = -2) {
    // Mirrors main_006AA7D4's 6-bl layout, including TWO add x0, xN, #0x1a0; bl pop_off sites before prep_off.
    img.emit(fn_off + 0x00, kNop);
    img.emit(fn_off + 0x04, encode_add_imm12(0, 19, 0x1a0));
    img.emit(fn_off + 0x08, encode_bl(fn_off + 0x08, SyntheticImage::kPopOff));
    img.emit(fn_off + 0x0C, kNop);
    img.emit(fn_off + 0x10, encode_add_imm12(0, 21, 0x1a0));
    img.emit(fn_off + 0x14, encode_bl(fn_off + 0x14, SyntheticImage::kPopOff));
    img.emit(fn_off + 0x18, kNop);
    img.emit(fn_off + 0x1C, encode_bl(fn_off + 0x1C, SyntheticImage::kPrepOff));
    img.emit(fn_off + 0x20, encode_cmp_w_imm12(22, 1));
    img.emit(fn_off + 0x24, encode_bl(fn_off + 0x24, SyntheticImage::kOpenOff));
    img.emit(fn_off + 0x28, encode_bl(fn_off + 0x28, SyntheticImage::kReadyOff));
    img.emit(fn_off + 0x2C, encode_tbz_w0(tbz_imm14));
    img.emit(fn_off + 0x30, encode_add_imm12(0, 20, 0x200));
    img.emit(fn_off + 0x34, encode_bl(fn_off + 0x34, SyntheticImage::kFinishOff));
    img.emit(fn_off + 0x38, kRet);
}

void test_scanner_positive_and_replacement() {
    for (int32_t tbz_off : {-2, -1}) {
        SyntheticImage img;
        emit_canonical_async_reader(img, SyntheticImage::kFnOff, tbz_off);

        const auto m = img.scan();
        assert(m.found);
        assert(m.fn_off == SyntheticImage::kFnOff);
        assert(m.pop_off == SyntheticImage::kPopOff);
        assert(m.prep_off == SyntheticImage::kPrepOff);
        assert(m.open_off == SyntheticImage::kOpenOff);
        assert(m.ready_off == SyntheticImage::kReadyOff);
        assert(m.finish_off == SyntheticImage::kFinishOff);

        assert(img.table[m.fn_off >> 2] == stub_fn_f);
        img.table[m.fn_off >> 2] = stub_wrapper;
        assert(img.table[SyntheticImage::kFnOff >> 2] == stub_wrapper);
    }
    std::printf("[PASS] test_scanner_positive_and_replacement\n");
}

void test_scanner_next_fn_boundary() {
    // Adjacent function entry right before finish_bl must stop candidate body_end before finish_bl.
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        img.table[(SyntheticImage::kFnOff + 0x30) >> 2] = stub_fn_f;  // next_fn_off right at add #0x200
        const auto m = img.scan();
        assert(!m.found);
    }
    // Adjacent function entry right before open_bl must also isolate the candidate body.
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        img.table[(SyntheticImage::kFnOff + 0x20) >> 2] = stub_fn_f;
        const auto m = img.scan();
        assert(!m.found);
    }
    // Adjacent unrelated function AFTER kRet must not interfere with the valid candidate.
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        const uint64_t next_fn = SyntheticImage::kFnOff + 0x3C;
        img.table[next_fn >> 2] = stub_fn_f;
        img.emit(next_fn + 0x00, encode_add_imm12(0, 8, 0x200));
        img.emit(next_fn + 0x04, encode_bl(next_fn + 0x04, SyntheticImage::kPopOff));
        const auto m = img.scan();
        assert(m.found && m.fn_off == SyntheticImage::kFnOff);
    }
    std::printf("[PASS] test_scanner_next_fn_boundary\n");
}

void test_scanner_negative_cases() {
    // 1. Mismatched pop_off between the two add x0, xN, #0x1a0; bl sites
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        constexpr uint64_t kAltPopOff = 0x90;
        img.table[kAltPopOff >> 2] = stub_fn_a;
        img.emit(SyntheticImage::kFnOff + 0x14, encode_bl(SyntheticImage::kFnOff + 0x14, kAltPopOff));
        assert(!img.scan().found);
    }
    // 2. Missing tbz (replaced with NOP) and out-of-range tbz
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        img.emit(SyntheticImage::kFnOff + 0x2C, kNop);
        assert(!img.scan().found);

        img.emit(SyntheticImage::kFnOff + 0x2C, encode_tbz_w0(2));
        assert(!img.scan().found);

        img.emit(SyntheticImage::kFnOff + 0x2C, encode_tbz_w0(-5));
        assert(!img.scan().found);
    }
    // 3. Non-distinct helper targets (e.g., open_off == finish_off)
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        img.emit(SyntheticImage::kFnOff + 0x34, encode_bl(SyntheticImage::kFnOff + 0x34, SyntheticImage::kOpenOff));
        assert(!img.scan().found);
    }
    // 4. pop_off == prep_off (only one add #0x1a0; bl and its target equals prep_off)
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        img.emit(SyntheticImage::kFnOff + 0x04, kNop);
        img.emit(SyntheticImage::kFnOff + 0x08, kNop);
        img.emit(SyntheticImage::kFnOff + 0x14, encode_bl(SyntheticImage::kFnOff + 0x14, SyntheticImage::kPrepOff));
        assert(!img.scan().found);
    }
    // 5. Missing cmp wN, #1 before open_bl
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        img.emit(SyntheticImage::kFnOff + 0x20, kNop);
        assert(!img.scan().found);
    }
    // 6. Missing add x0, xN, #0x200 before finish_bl
    {
        SyntheticImage img;
        emit_canonical_async_reader(img);
        img.emit(SyntheticImage::kFnOff + 0x30, kNop);
        assert(!img.scan().found);
    }
    std::printf("[PASS] test_scanner_negative_cases\n");
}

struct alignas(64) FakeTask {
    uint8_t pad0[0x30]{};
    uint64_t handle_obj = 0;   // +0x30
    uint8_t pad1[0x08]{};
    uint32_t open_flag = 0;    // +0x40
    uint8_t pad2[0x3C]{};
    uint8_t ready_flag = 0;    // +0x80
};
static_assert(offsetof(FakeTask, handle_obj) == 0x30);
static_assert(offsetof(FakeTask, open_flag) == 0x40);
static_assert(offsetof(FakeTask, ready_flag) == 0x80);

struct alignas(64) FakeReader {
    uint8_t pad0[0x08]{};
    uint64_t sub_base = 0;     // +0x08
    uint8_t active = 0;        // +0x10
};
static_assert(offsetof(FakeReader, sub_base) == 0x08);
static_assert(offsetof(FakeReader, active) == 0x10);

struct WrapperHarness {
    static inline WrapperHarness* s_active = nullptr;

    FakeReader reader{};
    FakeTask task{};
    uint64_t reader_addr = 0;
    uint64_t task_addr = 0;
    uint64_t sub_base_val = 0x50000000ull;

    std::atomic<uint64_t> job_seq{0};
    std::atomic<uint64_t> done_seq{0};
    std::atomic<bool> stop_worker{false};
    std::atomic<bool> worker_clear_open{true};

    std::atomic<int> pop_calls{0};
    std::atomic<int> prep_calls{0};
    std::atomic<int> ready_calls{0};
    std::atomic<int> open_calls{0};
    std::atomic<int> finish_calls{0};
    std::atomic<int> race_violations{0};

    int queue_items = 1;
    int unwind_at_stage = 0;  // 1=pop, 2=prep, 3=ready, 4=open, 5=finish

    WrapperHarness() {
        reader_addr = reinterpret_cast<uint64_t>(&reader);
        task_addr = reinterpret_cast<uint64_t>(&task);
        reader.sub_base = sub_base_val;
        s_active = this;
    }
    ~WrapperHarness() {
        if (s_active == this) s_active = nullptr;
    }

    static void pop_fn(nx::CPU& c) {
        auto* h = s_active;
        assert(c.x[0] == h->sub_base_val + 0x1a0);
        const int idx = h->pop_calls.fetch_add(1, std::memory_order_relaxed);
        if (h->unwind_at_stage == 1) {
            c.unwinding = 2;
            c.x[0] = h->task_addr;
            return;
        }
        if (idx < h->queue_items) {
            c.x[0] = h->task_addr;
        } else {
            nx::st_rel<uint8_t>(h->reader_addr + 0x10, 0);
            c.x[0] = 0;
        }
    }

    static void prep_fn(nx::CPU& c) {
        auto* h = s_active;
        assert(c.x[0] == h->task_addr);
        h->prep_calls.fetch_add(1, std::memory_order_relaxed);
        if (h->unwind_at_stage == 2) {
            c.unwinding = 2;
            return;
        }
        if (h->worker_clear_open.load(std::memory_order_relaxed)) {
            h->job_seq.fetch_add(1, std::memory_order_release);
        }
    }

    static void ready_fn(nx::CPU& c) {
        auto* h = s_active;
        assert(c.x[0] == h->task_addr);
        h->ready_calls.fetch_add(1, std::memory_order_relaxed);
        if (h->unwind_at_stage == 3) {
            c.unwinding = 2;
            c.x[0] = 0;
            return;
        }
        c.x[0] = nx::ld_acq<uint8_t>(h->task_addr + 0x80) & 1u;
    }

    static void open_fn(nx::CPU& c) {
        auto* h = s_active;
        assert(c.x[0] == h->task_addr);
        h->open_calls.fetch_add(1, std::memory_order_relaxed);
        if ((nx::ld_acq<uint8_t>(h->task_addr + 0x80) & 1u) == 0 ||
            nx::ld<uint64_t>(h->task_addr + 0x30) == 0) {
            h->race_violations.fetch_add(1, std::memory_order_relaxed);
        }
        if (h->unwind_at_stage == 4) {
            c.unwinding = 2;
        }
    }

    static void finish_fn(nx::CPU& c) {
        auto* h = s_active;
        assert(c.x[0] == h->sub_base_val + 0x200);
        assert(c.x[1] == h->task_addr);
        h->finish_calls.fetch_add(1, std::memory_order_relaxed);
        if (h->unwind_at_stage == 5) {
            c.unwinding = 2;
            return;
        }
        if (h->pop_calls.load(std::memory_order_relaxed) >= h->queue_items) {
            nx::st_rel<uint8_t>(h->reader_addr + 0x10, 0);
        }
    }

    void run(nx::CPU& c) {
        nx::mps_guards::run_async_reader_wrapper(
            c,
            [](uint64_t a) { return nx::ld_acq<uint8_t>(a); },
            [](uint64_t a) { return nx::ld_acq<uint32_t>(a); },
            [](uint64_t a) { return nx::ld<uint64_t>(a); },
            []() { std::this_thread::yield(); },
            pop_fn, prep_fn, open_fn, ready_fn, finish_fn);
    }
};

void test_toctou_concurrency_stress() {
    WrapperHarness h;
    h.worker_clear_open.store(true, std::memory_order_relaxed);

    std::thread worker([&] {
        uint64_t seen = 0;
        while (!h.stop_worker.load(std::memory_order_acquire)) {
            const uint64_t target = h.job_seq.load(std::memory_order_acquire);
            if (target == seen) {
                std::this_thread::yield();
                continue;
            }
            seen = target;
            // Reproduces the exact worker sequence from SR-27E748:
            // clear *(task + 0x30) and *(task + 0x40) BEFORE setting *(task + 0x80) |= 1.
            nx::st<uint64_t>(h.task_addr + 0x30, 0);
            nx::st_rel<uint32_t>(h.task_addr + 0x40, 0);
            nx::st_rel<uint8_t>(h.task_addr + 0x80, 1);
            h.done_seq.store(seen, std::memory_order_release);
        }
    });

    constexpr int kIters = 10000;
    for (int i = 0; i < kIters; ++i) {
        h.queue_items = 1;
        h.pop_calls.store(0, std::memory_order_relaxed);
        h.prep_calls.store(0, std::memory_order_relaxed);
        h.ready_calls.store(0, std::memory_order_relaxed);
        h.open_calls.store(0, std::memory_order_relaxed);
        h.finish_calls.store(0, std::memory_order_relaxed);

        h.task.handle_obj = 0xCAFEBABE12345678ull;
        nx::st_rel<uint32_t>(h.task_addr + 0x40, 1);
        nx::st_rel<uint8_t>(h.task_addr + 0x80, 0);
        nx::st_rel<uint8_t>(h.reader_addr + 0x10, 1);

        nx::CPU c{};
        c.x[0] = h.reader_addr;
        h.run(c);

        assert(c.unwinding == 0);
        assert(h.pop_calls.load(std::memory_order_relaxed) == 1);
        assert(h.prep_calls.load(std::memory_order_relaxed) == 1);
        assert(h.ready_calls.load(std::memory_order_relaxed) >= 1);
        assert(h.open_calls.load(std::memory_order_relaxed) == 0);
        assert(h.finish_calls.load(std::memory_order_relaxed) == 1);
        assert(h.race_violations.load(std::memory_order_relaxed) == 0);
    }

    h.stop_worker.store(true, std::memory_order_release);
    worker.join();
    std::printf("[PASS] test_toctou_concurrency_stress (%d iterations, 0 violations)\n", kIters);
}

void test_wrapper_edge_cases() {
    // 1. *(task + 0x40) == 1 persistence when ready is published -> open_fn MUST execute with valid *(task + 0x30).
    {
        WrapperHarness h;
        h.worker_clear_open.store(false, std::memory_order_relaxed);
        h.task.handle_obj = 0xDEADBEEF00001234ull;
        nx::st_rel<uint32_t>(h.task_addr + 0x40, 1);
        nx::st_rel<uint8_t>(h.task_addr + 0x80, 0);
        nx::st_rel<uint8_t>(h.reader_addr + 0x10, 1);

        std::thread publisher([&] {
            while (h.ready_calls.load(std::memory_order_acquire) == 0) {
                std::this_thread::yield();
            }
            nx::st_rel<uint8_t>(h.task_addr + 0x80, 1);
        });

        nx::CPU c{};
        c.x[0] = h.reader_addr;
        h.run(c);
        publisher.join();

        assert(h.open_calls.load(std::memory_order_relaxed) == 1);
        assert(h.race_violations.load(std::memory_order_relaxed) == 0);
        assert(h.finish_calls.load(std::memory_order_relaxed) == 1);
    }

    // 2. task == 0 (empty queue) -> skips prep/ready/open/finish and exits once reader+0x10 clears.
    {
        WrapperHarness h;
        h.worker_clear_open.store(false, std::memory_order_relaxed);
        h.queue_items = 0;
        nx::st_rel<uint8_t>(h.reader_addr + 0x10, 1);

        nx::CPU c{};
        c.x[0] = h.reader_addr;
        h.run(c);

        assert(h.pop_calls.load(std::memory_order_relaxed) == 1);
        assert(h.prep_calls.load(std::memory_order_relaxed) == 0);
        assert(h.ready_calls.load(std::memory_order_relaxed) == 0);
        assert(h.open_calls.load(std::memory_order_relaxed) == 0);
        assert(h.finish_calls.load(std::memory_order_relaxed) == 0);
    }

    // 3. reader == 0 -> returns immediately without calling any helper.
    {
        WrapperHarness h;
        nx::CPU c{};
        c.x[0] = 0;
        h.run(c);
        assert(h.pop_calls.load(std::memory_order_relaxed) == 0);
        assert(h.prep_calls.load(std::memory_order_relaxed) == 0);
        assert(h.ready_calls.load(std::memory_order_relaxed) == 0);
        assert(h.open_calls.load(std::memory_order_relaxed) == 0);
        assert(h.finish_calls.load(std::memory_order_relaxed) == 0);
    }

    // 4. c.unwinding != 0 propagation after each helper call stage (1=pop, 2=prep, 3=ready, 4=open, 5=finish).
    for (int stage = 1; stage <= 5; ++stage) {
        WrapperHarness h;
        h.worker_clear_open.store(false, std::memory_order_relaxed);
        h.unwind_at_stage = stage;
        h.task.handle_obj = 0x12345678ull;
        nx::st_rel<uint32_t>(h.task_addr + 0x40, 1);
        nx::st_rel<uint8_t>(h.task_addr + 0x80, 1);
        nx::st_rel<uint8_t>(h.reader_addr + 0x10, 1);

        nx::CPU c{};
        c.x[0] = h.reader_addr;
        h.run(c);

        assert(c.unwinding == 2);
        assert(h.pop_calls.load(std::memory_order_relaxed) == 1);
        assert(h.prep_calls.load(std::memory_order_relaxed) == (stage >= 2 ? 1 : 0));
        assert(h.ready_calls.load(std::memory_order_relaxed) == (stage >= 3 ? 1 : 0));
        assert(h.open_calls.load(std::memory_order_relaxed) == (stage >= 4 ? 1 : 0));
        assert(h.finish_calls.load(std::memory_order_relaxed) == (stage >= 5 ? 1 : 0));
    }

    // 5. Callee-saved register preservation (x19..x29, x31 SP, v8..v15).
    {
        WrapperHarness h;
        h.worker_clear_open.store(false, std::memory_order_relaxed);
        h.task.handle_obj = 0x9988776655443322ull;
        nx::st_rel<uint32_t>(h.task_addr + 0x40, 1);
        nx::st_rel<uint8_t>(h.task_addr + 0x80, 1);
        nx::st_rel<uint8_t>(h.reader_addr + 0x10, 1);

        nx::CPU c{};
        for (int r = 19; r <= 29; ++r) c.x[r] = 0xA000000000000000ull + uint64_t(r);
        c.x[31] = 0x7FFF12345670ull;
        for (int v = 8; v <= 15; ++v) {
            c.v[v].u64[0] = 0xB000000000000000ull + uint64_t(v);
            c.v[v].u64[1] = 0xC000000000000000ull + uint64_t(v);
        }
        c.x[0] = h.reader_addr;
        h.run(c);

        for (int r = 19; r <= 29; ++r) {
            assert(c.x[r] == 0xA000000000000000ull + uint64_t(r));
        }
        assert(c.x[31] == 0x7FFF12345670ull);
        for (int v = 8; v <= 15; ++v) {
            assert(c.v[v].u64[0] == 0xB000000000000000ull + uint64_t(v));
            assert(c.v[v].u64[1] == 0xC000000000000000ull + uint64_t(v));
        }
    }

    std::printf("[PASS] test_wrapper_edge_cases\n");
}

}  // namespace

int main() {
    test_scanner_positive_and_replacement();
    test_scanner_next_fn_boundary();
    test_scanner_negative_cases();
    test_toctou_concurrency_stress();
    test_wrapper_edge_cases();
    std::printf("ALL async_reader_guard_test checks passed.\n");
    return 0;
}
