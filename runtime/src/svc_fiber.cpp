// nn::os::Fiber HLE backed by native Win32 Fibers (Windows) or POSIX ucontext (Linux) so NPLN/gRPC fibers context-switch cleanly on x86_64.
#if defined(__APPLE__)
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <nx/runtime.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <ucontext.h>
#endif

namespace nx {

void backtrace(CPU&);

namespace {

unsigned long current_tid() {
#if defined(_WIN32)
    return static_cast<unsigned long>(GetCurrentThreadId());
#else
    return static_cast<unsigned long>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
}

struct HostFiber {
    uint64_t guest_fiber = 0;
    uint64_t caller_guest = 0;
    uint64_t entry = 0;
    uint64_t arg = 0;
    uint64_t stack_top = 0;
    std::atomic<bool> active{false};
    std::atomic<bool> finished{false};
    CPU cpu{};
#if defined(_WIN32)
    void* win_fiber = nullptr;
#else
    ucontext_t uctx{};
    std::vector<uint8_t> host_stack;
    bool has_ctx = false;
#endif
};

std::mutex g_fiber_mu;
std::unordered_map<uint64_t, HostFiber*> g_fibers;

#if defined(_WIN32)
struct ThreadFiberState {
    void* root_fiber = nullptr;
    uint64_t current_guest = 0;
    HostFiber* current_host = nullptr;
    HostFiber* prev_to_release = nullptr;
    bool pending_longjmp = false;
    uint64_t pending_longjmp_buf = 0;
    uint64_t pending_longjmp_val = 0;
    uint32_t pending_longjmp_hops = 0;
};

DWORD fiber_tls_slot() {
    static const DWORD slot = TlsAlloc();
    return slot;
}

__attribute__((noinline)) ThreadFiberState& thread_fiber_state() {
    const DWORD slot = fiber_tls_slot();
    auto* st = static_cast<ThreadFiberState*>(TlsGetValue(slot));
    if (!st) {
        st = new ThreadFiberState();
        TlsSetValue(slot, st);
    }
    return *st;
}

__attribute__((noinline)) void read_thread_tls_ptrs(uint64_t& tpidr, uint64_t& tpidrro) {
    asm volatile("" ::: "memory");
    CPU& c = current_cpu();
    tpidr = c.tpidr;
    tpidrro = c.tpidrro;
}

__attribute__((noinline)) void win_switch_fiber(void* target_win) {
    asm volatile("" ::: "memory");
    ::SwitchToFiber(target_win);
    asm volatile("" ::: "memory");
}

void release_prev_fiber() {
    auto& st = thread_fiber_state();
    if (st.prev_to_release) {
        st.prev_to_release->active.store(false, std::memory_order_release);
        st.prev_to_release = nullptr;
    }
}
#else
struct ThreadFiberState {
    ucontext_t root_ctx{};
    bool has_root = false;
    uint64_t current_guest = 0;
    HostFiber* current_host = nullptr;
    HostFiber* prev_to_release = nullptr;
    bool pending_longjmp = false;
    uint64_t pending_longjmp_buf = 0;
    uint64_t pending_longjmp_val = 0;
    uint32_t pending_longjmp_hops = 0;
};

pthread_key_t fiber_tls_key() {
    static const pthread_key_t key = []() {
        pthread_key_t k{};
        pthread_key_create(&k, [](void* p) { delete static_cast<ThreadFiberState*>(p); });
        return k;
    }();
    return key;
}

__attribute__((noinline)) ThreadFiberState& thread_fiber_state() {
    asm volatile("" ::: "memory");
    const pthread_key_t key = fiber_tls_key();
    auto* st = static_cast<ThreadFiberState*>(pthread_getspecific(key));
    if (!st) {
        st = new ThreadFiberState();
        pthread_setspecific(key, st);
    }
    return *st;
}

__attribute__((noinline)) void read_thread_tls_ptrs(uint64_t& tpidr, uint64_t& tpidrro) {
    asm volatile("" ::: "memory");
    CPU& c = current_cpu();
    tpidr = c.tpidr;
    tpidrro = c.tpidrro;
}

void release_prev_fiber() {
    auto& st = thread_fiber_state();
    if (st.prev_to_release) {
        st.prev_to_release->active.store(false, std::memory_order_release);
        st.prev_to_release = nullptr;
    }
}

__attribute__((noinline)) void posix_switch_fiber(ucontext_t* from_ctx, ucontext_t* to_ctx) {
    asm volatile("" ::: "memory");
    ::swapcontext(from_ctx, to_ctx);
    asm volatile("" ::: "memory");
}
#endif

void acquire_target_fiber(HostFiber* hf) {
    if (!hf) return;
    while (hf->active.exchange(true, std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}

void write_thread_current_fiber(uint64_t tpidrro, uint64_t guest_fiber) {
    if (!tpidrro) return;
    const uint64_t thread_ptr = ld<uint64_t>(tpidrro + 0x1F8);
    if (thread_ptr) st<uint64_t>(thread_ptr + 0x70, guest_fiber);
}

#if defined(_WIN32)
VOID WINAPI fiber_entry_proc(PVOID param) {
    release_prev_fiber();
    auto* hf = static_cast<HostFiber*>(param);
    read_thread_tls_ptrs(hf->cpu.tpidr, hf->cpu.tpidrro);
    hf->cpu.x[0] = hf->arg;
    hf->cpu.x[29] = 0;
    hf->cpu.x[30] = 0;
    hf->cpu.x[31] = hf->stack_top;
    try {
        call(hf->cpu, hf->entry);
    } catch (const FiberCancelException&) {
        hf->cpu.x[0] = 0;
    }
    if (hf->cpu.unwinding == 2) {
        const uint64_t jmp_buf = hf->cpu.unwind_exc;
        const uint64_t jmp_val = hf->cpu.unwind_val;
        hf->cpu.unwinding = 0;
        auto& fiber_st = thread_fiber_state();
        uint64_t next_guest = 0;
        HostFiber* target_hf = nullptr;
        void* target_win = fiber_st.root_fiber;
        if (hf->caller_guest != 0 && hf->caller_guest != hf->guest_fiber && fiber_st.pending_longjmp_hops < 64) {
            std::lock_guard lk(g_fiber_mu);
            auto it = g_fibers.find(hf->caller_guest);
            if (it != g_fibers.end() && it->second != hf &&
                !it->second->finished.load(std::memory_order_acquire) && it->second->win_fiber) {
                next_guest = hf->caller_guest;
                target_hf = it->second;
                target_win = target_hf->win_fiber;
            }
        }
        if (!target_win) {
            fatal("longjmp to buffer %llx with no setjmp frame (fiber %llx)",
                  (unsigned long long)jmp_buf, (unsigned long long)hf->guest_fiber);
        }
        hf->finished.store(true, std::memory_order_release);
        if (hf->guest_fiber) st<uint8_t>(hf->guest_fiber + 0x20, 4);  // FiberStatus_Exited
        if (next_guest) st<uint8_t>(next_guest + 0x20, 2);            // FiberStatus_Running
        static int lj_logs = 0;
        if (lj_logs < 25) {
            ++lj_logs;
            log("fiber: [tid=%lu] cross-fiber longjmp buf=%llx val=%llu (%llx -> %llx)",
                (unsigned long)GetCurrentThreadId(), (unsigned long long)jmp_buf,
                (unsigned long long)jmp_val, (unsigned long long)hf->guest_fiber,
                (unsigned long long)next_guest);
        }
        acquire_target_fiber(target_hf);
        uint64_t tpidr = 0, tpidrro = 0;
        read_thread_tls_ptrs(tpidr, tpidrro);
        {
            auto& st = thread_fiber_state();
            st.current_guest = next_guest;
            st.current_host = target_hf;
            st.prev_to_release = hf;
            st.pending_longjmp = true;
            st.pending_longjmp_buf = jmp_buf;
            st.pending_longjmp_val = jmp_val;
            ++st.pending_longjmp_hops;
        }
        if (target_hf) {
            target_hf->cpu.tpidr = tpidr;
            target_hf->cpu.tpidrro = tpidrro;
        }
        write_thread_current_fiber(tpidrro, next_guest);
        win_switch_fiber(target_win);
        return;
    } else if (hf->cpu.unwinding == 1) {
        hf->cpu.unwinding = 0;
        hf->cpu.x[0] = 0;
    }
    hf->finished.store(true, std::memory_order_release);
    if (hf->guest_fiber) st<uint8_t>(hf->guest_fiber + 0x20, 4);  // FiberStatus_Exited
    const uint64_t next_guest = hf->cpu.x[0];
    if (next_guest) st<uint8_t>(next_guest + 0x20, 2);  // FiberStatus_Running
    static int ret_logs = 0;
    if (ret_logs < 25) {
        ++ret_logs;
        log("fiber: [tid=%lu] entry_return %llx -> %llx", (unsigned long)GetCurrentThreadId(),
            (unsigned long long)hf->guest_fiber, (unsigned long long)next_guest);
    }
    HostFiber* target_hf = nullptr;
    void* target_win = thread_fiber_state().root_fiber;
    if (next_guest) {
        std::lock_guard lk(g_fiber_mu);
        auto it = g_fibers.find(next_guest);
        if (it != g_fibers.end() && it->second->win_fiber) {
            target_hf = it->second;
            target_win = target_hf->win_fiber;
        }
    }
    acquire_target_fiber(target_hf);
    uint64_t tpidr = 0, tpidrro = 0;
    read_thread_tls_ptrs(tpidr, tpidrro);
    {
        auto& st = thread_fiber_state();
        st.current_guest = next_guest;
        st.current_host = target_hf;
        st.prev_to_release = hf;
    }
    if (target_hf) {
        target_hf->cpu.tpidr = tpidr;
        target_hf->cpu.tpidrro = tpidrro;
    }
    write_thread_current_fiber(tpidrro, next_guest);
    if (target_win) win_switch_fiber(target_win);
}
#else
void posix_fiber_entry(uint32_t lo, uint32_t hi) {
    release_prev_fiber();
    const uintptr_t ptr_val = (uintptr_t(hi) << 32) | uintptr_t(lo);
    auto* hf = reinterpret_cast<HostFiber*>(ptr_val);
    read_thread_tls_ptrs(hf->cpu.tpidr, hf->cpu.tpidrro);
    hf->cpu.x[0] = hf->arg;
    hf->cpu.x[29] = 0;
    hf->cpu.x[30] = 0;
    hf->cpu.x[31] = hf->stack_top;
    try {
        call(hf->cpu, hf->entry);
    } catch (const FiberCancelException&) {
        hf->cpu.x[0] = 0;
    }
    if (hf->cpu.unwinding == 2) {
        const uint64_t jmp_buf = hf->cpu.unwind_exc;
        const uint64_t jmp_val = hf->cpu.unwind_val;
        hf->cpu.unwinding = 0;
        auto& fiber_st = thread_fiber_state();
        uint64_t next_guest = 0;
        HostFiber* target_hf = nullptr;
        ucontext_t* target_ctx = fiber_st.has_root ? &fiber_st.root_ctx : nullptr;
        if (hf->caller_guest != 0 && hf->caller_guest != hf->guest_fiber && fiber_st.pending_longjmp_hops < 64) {
            std::lock_guard lk(g_fiber_mu);
            auto it = g_fibers.find(hf->caller_guest);
            if (it != g_fibers.end() && it->second != hf &&
                !it->second->finished.load(std::memory_order_acquire) && it->second->has_ctx) {
                next_guest = hf->caller_guest;
                target_hf = it->second;
                target_ctx = &target_hf->uctx;
            }
        }
        if (!target_ctx) {
            fatal("longjmp to buffer %llx with no setjmp frame (fiber %llx)",
                  (unsigned long long)jmp_buf, (unsigned long long)hf->guest_fiber);
        }
        hf->finished.store(true, std::memory_order_release);
        if (hf->guest_fiber) st<uint8_t>(hf->guest_fiber + 0x20, 4);  // FiberStatus_Exited
        if (next_guest) st<uint8_t>(next_guest + 0x20, 2);            // FiberStatus_Running
        static int lj_logs = 0;
        if (lj_logs < 25) {
            ++lj_logs;
            log("fiber: [tid=%lu] cross-fiber longjmp buf=%llx val=%llu (%llx -> %llx)",
                current_tid(), (unsigned long long)jmp_buf,
                (unsigned long long)jmp_val, (unsigned long long)hf->guest_fiber,
                (unsigned long long)next_guest);
        }
        acquire_target_fiber(target_hf);
        uint64_t tpidr = 0, tpidrro = 0;
        read_thread_tls_ptrs(tpidr, tpidrro);
        {
            auto& st = thread_fiber_state();
            st.current_guest = next_guest;
            st.current_host = target_hf;
            st.prev_to_release = hf;
            st.pending_longjmp = true;
            st.pending_longjmp_buf = jmp_buf;
            st.pending_longjmp_val = jmp_val;
            ++st.pending_longjmp_hops;
        }
        if (target_hf) {
            target_hf->cpu.tpidr = tpidr;
            target_hf->cpu.tpidrro = tpidrro;
        }
        write_thread_current_fiber(tpidrro, next_guest);
        ::setcontext(target_ctx);
        return;
    } else if (hf->cpu.unwinding == 1) {
        hf->cpu.unwinding = 0;
        hf->cpu.x[0] = 0;
    }
    hf->finished.store(true, std::memory_order_release);
    if (hf->guest_fiber) st<uint8_t>(hf->guest_fiber + 0x20, 4);  // FiberStatus_Exited
    const uint64_t next_guest = hf->cpu.x[0];
    if (next_guest) st<uint8_t>(next_guest + 0x20, 2);  // FiberStatus_Running
    static int ret_logs = 0;
    if (ret_logs < 25) {
        ++ret_logs;
        log("fiber: [tid=%lu] entry_return %llx -> %llx", current_tid(),
            (unsigned long long)hf->guest_fiber, (unsigned long long)next_guest);
    }
    HostFiber* target_hf = nullptr;
    ucontext_t* target_ctx = nullptr;
    if (next_guest) {
        std::lock_guard lk(g_fiber_mu);
        auto it = g_fibers.find(next_guest);
        if (it != g_fibers.end() && it->second->has_ctx) {
            target_hf = it->second;
            target_ctx = &target_hf->uctx;
        }
    }
    if (!target_ctx) target_ctx = &thread_fiber_state().root_ctx;
    acquire_target_fiber(target_hf);
    uint64_t tpidr = 0, tpidrro = 0;
    read_thread_tls_ptrs(tpidr, tpidrro);
    {
        auto& st = thread_fiber_state();
        st.current_guest = next_guest;
        st.current_host = target_hf;
        st.prev_to_release = hf;
    }
    if (target_hf) {
        target_hf->cpu.tpidr = tpidr;
        target_hf->cpu.tpidrro = tpidrro;
    }
    write_thread_current_fiber(tpidrro, next_guest);
    if (target_ctx) ::setcontext(target_ctx);
}
#endif

void hle_initialize_fiber(CPU& c) {
    const uint64_t fiber_ptr = c.x[0];
    const uint64_t entry = c.x[1];
    const uint64_t arg = c.x[2];
    const uint64_t stack = c.x[3];
    const uint64_t stack_size = c.x[4];
    if (!fiber_ptr || !entry) return;
    st<uint16_t>(fiber_ptr + 0x20, 1);  // status = Initialized (1), stack_guard = 0
    st<uint64_t>(fiber_ptr + 0x28, entry);
    st<uint64_t>(fiber_ptr + 0x30, arg);
    st<uint64_t>(fiber_ptr + 0x38, stack);
    st<uint64_t>(fiber_ptr + 0x40, stack);
    st<uint64_t>(fiber_ptr + 0x48, stack_size);

    static int init_logs = 0;
    if (init_logs < 200) {
        ++init_logs;
        log("fiber: [tid=%lu] InitializeFiber ptr=%llx entry=%llx arg=%llx lr=%s",
            current_tid(),
            (unsigned long long)fiber_ptr, (unsigned long long)entry,
            (unsigned long long)arg, describe(c.x[30]).c_str());
    }
    auto* hf = new HostFiber();
    hf->guest_fiber = fiber_ptr;
    hf->entry = entry;
    hf->arg = arg;
    hf->stack_top = (stack + stack_size) & ~15ull;
#if defined(_WIN32)
    const SIZE_T host_stack = SIZE_T(std::max<uint64_t>(stack_size, 2ull * 1024 * 1024));
    hf->win_fiber = CreateFiber(host_stack, fiber_entry_proc, hf);
#else
    const size_t host_stack = std::max<size_t>(size_t(stack_size), 2u * 1024 * 1024);
    hf->host_stack.resize(host_stack);
    if (::getcontext(&hf->uctx) == 0) {
        hf->uctx.uc_stack.ss_sp = hf->host_stack.data();
        hf->uctx.uc_stack.ss_size = hf->host_stack.size();
        hf->uctx.uc_link = nullptr;
        const uintptr_t p = reinterpret_cast<uintptr_t>(hf);
        const uint32_t lo = uint32_t(p & 0xFFFFFFFFu);
        const uint32_t hi = uint32_t((uint64_t(p) >> 32) & 0xFFFFFFFFu);
        ::makecontext(&hf->uctx, reinterpret_cast<void (*)()>(posix_fiber_entry), 2, lo, hi);
        hf->has_ctx = true;
    }
#endif
    HostFiber* old_hf = nullptr;
    {
        std::lock_guard lk(g_fiber_mu);
        if (auto it = g_fibers.find(fiber_ptr); it != g_fibers.end()) {
            old_hf = it->second;
        }
        g_fibers[fiber_ptr] = hf;
    }
    if (old_hf) {
        while (old_hf->active.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
#if defined(_WIN32)
        if (old_hf->win_fiber && old_hf->win_fiber != GetCurrentFiber()) DeleteFiber(old_hf->win_fiber);
#endif
        delete old_hf;
    }
}

void hle_switch_to_fiber(CPU& c) {
#if defined(_WIN32)
    const uint64_t target_guest = c.x[0];
    void* root_fiber = nullptr;
    uint64_t cur_guest = 0;
    HostFiber* cur_host = nullptr;
    {
        auto& st = thread_fiber_state();
        if (!st.root_fiber) {
            st.root_fiber = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(nullptr);
        }
        root_fiber = st.root_fiber;
        cur_guest = st.current_guest;
        cur_host = st.current_host;
    }
    HostFiber* target_hf = nullptr;
    void* target_win = nullptr;
    if (target_guest == 0) {
        target_win = root_fiber;
    } else {
        std::lock_guard lk(g_fiber_mu);
        auto it = g_fibers.find(target_guest);
        if (it != g_fibers.end()) {
            target_hf = it->second;
            target_win = target_hf->win_fiber;
        }
    }
    static int sw_logs = 0;
    if (sw_logs < 80) {
        ++sw_logs;
        log("fiber: [tid=%lu] SwitchToFiber %llx -> %llx", (unsigned long)GetCurrentThreadId(),
            (unsigned long long)cur_guest, (unsigned long long)target_guest);
        if (sw_logs <= 15 && cur_guest != 0 && target_guest == 0) {
            backtrace(c);
        }
    }
    if (target_guest == cur_guest) return;
    if (!target_win) return;
    if (target_hf && target_hf->finished.load(std::memory_order_acquire)) return;
    acquire_target_fiber(target_hf);
    if (cur_guest) st<uint8_t>(cur_guest + 0x20, 1);     // Suspended / Initialized
    if (target_guest) st<uint8_t>(target_guest + 0x20, 2);  // Running
    uint64_t tpidr = 0, tpidrro = 0;
    read_thread_tls_ptrs(tpidr, tpidrro);
    if (target_hf) target_hf->caller_guest = cur_guest;
    {
        auto& st = thread_fiber_state();
        st.current_guest = target_guest;
        st.current_host = target_hf;
        st.prev_to_release = cur_host;
        st.pending_longjmp_hops = 0;
    }
    if (target_hf && target_hf->cpu.x[30] == 0) {
        static int fr_logs = 0;
        if (fr_logs < 200) {
            ++fr_logs;
            log("fiber: [tid=%lu] first_run ptr=%llx arg=%llx", (unsigned long)GetCurrentThreadId(),
                (unsigned long long)target_guest, (unsigned long long)target_hf->arg);
        }
    }
    if (cur_host) {
        cur_host->cpu.x[29] = c.x[29];
        cur_host->cpu.x[30] = c.x[30];
    }
    if (target_hf) {
        target_hf->cpu.tpidr = tpidr;
        target_hf->cpu.tpidrro = tpidrro;
    }
    write_thread_current_fiber(tpidrro, target_guest);
    win_switch_fiber(target_win);
    release_prev_fiber();
    {
        auto& st = thread_fiber_state();
        st.current_guest = cur_guest;
        st.current_host = cur_host;
    }
    read_thread_tls_ptrs(c.tpidr, c.tpidrro);
    write_thread_current_fiber(c.tpidrro, cur_guest);
    {
        auto& st = thread_fiber_state();
        if (st.pending_longjmp) {
            c.unwind_exc = st.pending_longjmp_buf;
            c.unwind_val = st.pending_longjmp_val;
            c.unwinding = 2;
            st.pending_longjmp = false;
            st.pending_longjmp_buf = 0;
            st.pending_longjmp_val = 0;
        }
    }
#else
    const uint64_t target_guest = c.x[0];
    uint64_t cur_guest = 0;
    HostFiber* cur_host = nullptr;
    ucontext_t* from_ctx = nullptr;
    {
        auto& st = thread_fiber_state();
        if (!st.has_root) {
            ::getcontext(&st.root_ctx);
            st.has_root = true;
        }
        cur_guest = st.current_guest;
        cur_host = st.current_host;
        from_ctx = cur_host ? &cur_host->uctx : &st.root_ctx;
    }
    HostFiber* target_hf = nullptr;
    ucontext_t* target_ctx = nullptr;
    if (target_guest == 0) {
        target_ctx = &thread_fiber_state().root_ctx;
    } else {
        std::lock_guard lk(g_fiber_mu);
        auto it = g_fibers.find(target_guest);
        if (it != g_fibers.end() && it->second->has_ctx) {
            target_hf = it->second;
            target_ctx = &target_hf->uctx;
        }
    }
    static int sw_logs = 0;
    if (sw_logs < 80) {
        ++sw_logs;
        log("fiber: [tid=%lu] SwitchToFiber %llx -> %llx", current_tid(),
            (unsigned long long)cur_guest, (unsigned long long)target_guest);
    }
    if (target_guest == cur_guest) return;
    if (!target_ctx) return;
    if (target_hf && target_hf->finished.load(std::memory_order_acquire)) return;
    acquire_target_fiber(target_hf);
    uint64_t tpidr = 0, tpidrro = 0;
    read_thread_tls_ptrs(tpidr, tpidrro);
    if (target_hf) target_hf->caller_guest = cur_guest;
    {
        auto& st = thread_fiber_state();
        st.current_guest = target_guest;
        st.current_host = target_hf;
        st.prev_to_release = cur_host;
        st.pending_longjmp_hops = 0;
    }
    if (cur_host) {
        cur_host->cpu.x[29] = c.x[29];
        cur_host->cpu.x[30] = c.x[30];
    }
    if (target_hf) {
        target_hf->cpu.tpidr = tpidr;
        target_hf->cpu.tpidrro = tpidrro;
    }
    write_thread_current_fiber(tpidrro, target_guest);
    posix_switch_fiber(from_ctx, target_ctx);
    release_prev_fiber();
    {
        auto& st = thread_fiber_state();
        st.current_guest = cur_guest;
        st.current_host = cur_host;
    }
    read_thread_tls_ptrs(c.tpidr, c.tpidrro);
    write_thread_current_fiber(c.tpidrro, cur_guest);
    {
        auto& st = thread_fiber_state();
        if (st.pending_longjmp) {
            c.unwind_exc = st.pending_longjmp_buf;
            c.unwind_val = st.pending_longjmp_val;
            c.unwinding = 2;
            st.pending_longjmp = false;
            st.pending_longjmp_buf = 0;
            st.pending_longjmp_val = 0;
        }
    }
#endif
}

void hle_finalize_fiber(CPU& c) {
    const uint64_t fiber_ptr = c.x[0];
    if (fiber_ptr) st<uint8_t>(fiber_ptr + 0x20, 0);  // NotInitialized
    HostFiber* hf = nullptr;
    {
        std::lock_guard lk(g_fiber_mu);
        auto it = g_fibers.find(fiber_ptr);
        if (it != g_fibers.end()) {
            hf = it->second;
            g_fibers.erase(it);
        }
    }
    if (hf) {
        static int fin_logs = 0;
        if (fin_logs < 200) {
            ++fin_logs;
            log("fiber: [tid=%lu] FinalizeFiber %llx", current_tid(),
                (unsigned long long)fiber_ptr);
        }
        while (hf->active.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
#if defined(_WIN32)
        if (hf->win_fiber && hf->win_fiber != GetCurrentFiber()) DeleteFiber(hf->win_fiber);
#endif
        delete hf;
    }
}

void hle_get_current_fiber(CPU& c) {
    c.x[0] = thread_fiber_state().current_guest;
}

}  // namespace

void dump_active_fibers(std::string (*describe)(uint64_t)) {
    std::lock_guard lk(g_fiber_mu);
    for (const auto& [ptr, hf] : g_fibers) {
        if (!hf) continue;
        const bool is_active = hf->active.load(std::memory_order_acquire);
        std::string chain = describe(hf->cpu.x[30]);
        uint64_t fp = hf->cpu.x[29];
        for (int k = 0; k < 12 && fp && (fp & 7) == 0 && fp >= kModuleBase; k++) {
            uint64_t lr = ld<uint64_t>(fp + 8);
            if (!lr) break;
            chain += " < " + describe(lr);
            uint64_t next = ld<uint64_t>(fp);
            if (next <= fp) break;
            fp = next;
        }
        log("fibers: ptr=%llx active=%d entry=%s %s", (unsigned long long)ptr, is_active ? 1 : 0,
            describe(hf->entry).c_str(), chain.c_str());
    }
}

CPU* active_fiber_cpu() {
#if defined(_WIN32)
    auto* st = static_cast<ThreadFiberState*>(TlsGetValue(fiber_tls_slot()));
#else
    auto* st = static_cast<ThreadFiberState*>(pthread_getspecific(fiber_tls_key()));
#endif
    return st && st->current_host ? &st->current_host->cpu : nullptr;
}

bool cancel_current_fiber() {
    auto& fiber_st = thread_fiber_state();
    HostFiber* hf = fiber_st.current_host;
    if (!hf) return false;
#if defined(_WIN32)
    void* root_fiber = fiber_st.root_fiber;
    if (!root_fiber) return false;
#else
    if (!fiber_st.has_root) return false;
#endif
    hf->finished.store(true, std::memory_order_release);
    if (hf->guest_fiber) st<uint8_t>(hf->guest_fiber + 0x20, 4);  // FiberStatus_Exited
    static int cancel_logs = 0;
    if (cancel_logs < 25) {
        ++cancel_logs;
        log("fiber: [tid=%lu] cancel %llx -> 0", current_tid(), (unsigned long long)hf->guest_fiber);
    }
    uint64_t tpidr = 0, tpidrro = 0;
    read_thread_tls_ptrs(tpidr, tpidrro);
    fiber_st.current_guest = 0;
    fiber_st.current_host = nullptr;
    fiber_st.prev_to_release = hf;
    write_thread_current_fiber(tpidrro, 0);
#if defined(_WIN32)
    win_switch_fiber(root_fiber);
#else
    ::setcontext(&fiber_st.root_ctx);
#endif
    return true;
}

NX_HLE("_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi", hle_initialize_fiber);
NX_HLE("_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE", hle_switch_to_fiber);
NX_HLE("_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE", hle_finalize_fiber);
NX_HLE("_ZN2nn2os15GetCurrentFiberEv", hle_get_current_fiber);

}  // namespace nx
