// macOS host (Apple silicon): memory (mmap at fixed addresses), pthreads, an SDL3 window with a Metal layer for
// MoltenVK (VK_EXT_metal_surface), SDL3 gamepad + keyboard, SDL3 audio, a signal crash handler and main.
//
// Cocoa owns the main thread: main() starts the game (nx::boot) on its own thread and then runs the SDL event loop.
// Anything that touches the window (creating it, its Metal view) is done there; the game's threads ask for it and
// wait. Input and player settings live in platform_linux_input.cpp (shared SDL3 host layer via platform_linux.h).
//
// Data: NX_DATA_ROOT, portable <exe_dir>/data (when <exe_dir>/game-build exists), or
// ~/Library/Application Support/SuperstarsRecomp. Settings: <data root>/pc-settings.ini and NX_<KEY> env vars.
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach/thread_switch.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <SDL3/SDL_vulkan.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_METAL_EXT
#include <vulkan/vulkan.h>

#include <nx/game.h>
#include <nx/runtime.h>

#include "crash_recovery.h"
#include "kernel.h"
#include "nvn/nvn_vk.h"
#include "overlay/overlay.h"
#include "platform.h"
#include "platform_linux.h"

namespace nx {
void boot();
}

namespace nx::plat {

namespace {

// Work for the main thread (window creation), run between event polls.
std::mutex g_main_lock;
std::deque<std::function<void()>> g_main_work;

void run_on_main(std::function<void()> fn) {
    if (pthread_main_np()) {
        fn();
        return;
    }
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    {
        std::lock_guard lk(g_main_lock);
        g_main_work.push_back([&] {
            fn();
            std::lock_guard l2(m);
            done = true;
            cv.notify_one();
        });
    }
    std::unique_lock lk(m);
    cv.wait(lk, [&] { return done; });
}

SDL_MetalView g_view = nullptr;
void* g_layer = nullptr;  // CAMetalLayer*
std::atomic<bool> g_minimized{false};
std::atomic<uint32_t> g_pixel_w{0}, g_pixel_h{0};
std::vector<std::string> g_program_args;

std::string mac_self_exe() {
    uint32_t sz = 0;
    _NSGetExecutablePath(nullptr, &sz);
    if (sz == 0) return {};
    std::string buf(sz, '\0');
    if (_NSGetExecutablePath(buf.data(), &sz) != 0) return {};
    buf.resize(std::strlen(buf.c_str()));
    char real[PATH_MAX];
    if (realpath(buf.c_str(), real)) return std::string(real);
    return buf;
}

std::mutex g_data_root_mutex;
bool g_has_data_root_override = false;
bool g_data_root_loaded = false;
std::string g_data_root_value;

std::string clean_mac_root(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

bool mac_paths_same(const std::string& a, const std::string& b) {
    const auto pa = u8path(clean_mac_root(a)).lexically_normal();
    const auto pb = u8path(clean_mac_root(b)).lexically_normal();
    std::error_code ec;
    if (std::filesystem::exists(pa, ec) && std::filesystem::exists(pb, ec)) {
        const bool eq = std::filesystem::equivalent(pa, pb, ec);
        if (!ec) return eq;
    }
    return pa == pb;
}

std::filesystem::path mac_pointer_path() { return u8path(default_data_root()) / "data_root.txt"; }

}  // namespace

namespace linux_host {
SDL_Window* g_window = nullptr;
SDL_AudioStream* g_stream = nullptr;
}  // namespace linux_host
using linux_host::g_stream;
using linux_host::g_window;

// ---- memory ---------------------------------------------------------------------------------------------------

// Use Mach VM_FLAGS_FIXED without VM_FLAGS_OVERWRITE (true MAP_FIXED_NOREPLACE semantics on Darwin).
// Keep set_maximum = FALSE so plat::commit()'s mprotect(..., PROT_READ | PROT_WRITE) succeeds later.
bool reserve(uint64_t addr, uint64_t size) {
    mach_vm_address_t target = static_cast<mach_vm_address_t>(addr);
    const kern_return_t kr = mach_vm_allocate(mach_task_self(), &target, static_cast<mach_vm_size_t>(size),
                                              VM_FLAGS_FIXED);
    if (kr != KERN_SUCCESS) return false;
    if (static_cast<uint64_t>(target) != addr) {
        mach_vm_deallocate(mach_task_self(), target, static_cast<mach_vm_size_t>(size));
        return false;
    }
    if (mach_vm_protect(mach_task_self(), target, static_cast<mach_vm_size_t>(size), FALSE, VM_PROT_NONE) !=
        KERN_SUCCESS) {
        mach_vm_deallocate(mach_task_self(), target, static_cast<mach_vm_size_t>(size));
        return false;
    }
    return true;
}

// Reserve one contiguous aligned block anywhere macOS ASLR permits (Issue #52).
uint64_t reserve_anywhere(uint64_t size, uint64_t align) {
    const uint64_t page = static_cast<uint64_t>(getpagesize());
    if (align < page) align = page;
    if ((align & (align - 1)) != 0) align = 0x200000ull;

    const mach_vm_size_t total = static_cast<mach_vm_size_t>(size + align);
    mach_vm_address_t raw = 0;
    const kern_return_t kr = mach_vm_allocate(mach_task_self(), &raw, total, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) {
        log("memory: mach_vm_allocate(%#llx, ANYWHERE) failed: %d", (unsigned long long)total, int(kr));
        return 0;
    }

    const uint64_t raw_addr = static_cast<uint64_t>(raw);
    const uint64_t aligned = (raw_addr + align - 1) & ~(align - 1);
    const uint64_t lead = aligned - raw_addr;
    const uint64_t tail = (raw_addr + static_cast<uint64_t>(total)) - (aligned + size);
    if (lead) mach_vm_deallocate(mach_task_self(), raw, static_cast<mach_vm_size_t>(lead));
    if (tail)
        mach_vm_deallocate(mach_task_self(), static_cast<mach_vm_address_t>(aligned + size),
                           static_cast<mach_vm_size_t>(tail));

    if (mach_vm_protect(mach_task_self(), static_cast<mach_vm_address_t>(aligned),
                        static_cast<mach_vm_size_t>(size), FALSE, VM_PROT_NONE) != KERN_SUCCESS) {
        mach_vm_deallocate(mach_task_self(), static_cast<mach_vm_address_t>(aligned),
                           static_cast<mach_vm_size_t>(size));
        return 0;
    }
    return aligned;
}

bool commit(uint64_t addr, uint64_t size) {
    uint64_t page = uint64_t(getpagesize()) - 1;  // 16 KiB on Apple silicon
    uint64_t a = addr & ~page, e = (addr + size + page) & ~page;
    return mprotect(reinterpret_cast<void*>(a), e - a, PROT_READ | PROT_WRITE) == 0;
}

// The guest frees 4 KiB pages; Apple silicon pages are 16 KiB, and mprotect would take the neighbours of a partly
// freed page with it (SIGBUS in Wonder when nn::os's VAMM unmapped single pages). Only whole host pages are
// released; the freed part of a shared one is zeroed, which is what the guest would see if it maps it again.
void decommit(uint64_t addr, uint64_t size) {
    uint64_t page = uint64_t(getpagesize());
    uint64_t lo = (addr + page - 1) & ~(page - 1), hi = (addr + size) & ~(page - 1);
    if (lo >= hi) {
        std::memset(reinterpret_cast<void*>(addr), 0, size);
        return;
    }
    if (addr < lo) std::memset(reinterpret_cast<void*>(addr), 0, lo - addr);
    if (hi < addr + size) std::memset(reinterpret_cast<void*>(hi), 0, addr + size - hi);
    madvise(reinterpret_cast<void*>(lo), hi - lo, MADV_FREE);
    mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_NONE);
}

bool set_heap_size(uint64_t base, uint64_t old_size, uint64_t new_size) {
    if (new_size > old_size) return commit(base + old_size, new_size - old_size);
    if (new_size < old_size) decommit(base + new_size, old_size - new_size);
    return true;
}

bool ensure_heap_committed(uint64_t, uint64_t) { return true; }
uint64_t heap_committed_bytes() { return 0; }

// ---- threads and time -----------------------------------------------------------------------------------------

struct ThreadStart {
    ThreadFn fn;
    void* arg;
};

static void* thread_entry(void* p) {
    ThreadStart s = *static_cast<ThreadStart*>(p);
    delete static_cast<ThreadStart*>(p);
    // The game's threads (render, jobs, audio) are latency critical: default QoS lets macOS run them on the M1's
    // efficiency cores and stretch their sleeps and wakeups.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    s.fn(s.arg);
    return nullptr;
}

void start_thread(ThreadFn fn, void* arg, size_t stack_size) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, (stack_size + 0x3FFF) & ~size_t(0x3FFF));
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    pthread_create(&t, &a, thread_entry, new ThreadStart{fn, arg});
    pthread_attr_destroy(&a);
}

void exit_thread() { pthread_exit(nullptr); }
void exit_process(int code) {
    if (code == 0) nx::crash_recovery::on_clean_exit();
    nx::nvn::flush_pipeline_cache();
    nx::flush_log(1000);
    _exit(code);
}

void sleep_ns(int64_t ns) {
    timespec ts{time_t(ns / 1000000000), long(ns % 1000000000)};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

// macOS sched_yield drops the caller to priority 0 for a while: measured 20-180 us per call on the M1, and Wonder's
// job system yields after every job item and in its barriers, so the main thread spent ~60% of its frame there and
// the game's governor fell to 30 fps (docs/nvn/DEBUG.md #44). thread_switch with no hint (2-4 us) gives the core to
// another ready thread without that penalty. NX_YIELD=sched: the old call.
void yield() {
    static const bool sched = [] {
        const char* e = std::getenv("NX_YIELD");
        return e && std::strcmp(e, "sched") == 0;
    }();
    if (sched)
        sched_yield();
    else
        thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
}
bool wait_vblank() { return false; }
void set_thread_name(const char* name) { pthread_setname_np(name); }  // Darwin: the calling thread only

int64_t current_thread_id() {
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    return int64_t(tid);
}

bool profile(const int64_t*, const uint64_t* const*, size_t, int, const std::string&) { return false; }  // use Instruments

uint64_t monotonic_ns() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// ---- files and output -----------------------------------------------------------------------------------------

std::string getenv_utf8(const char* name) {
    const char* v = name ? std::getenv(name) : nullptr;
    return (v && *v) ? std::string(v) : std::string{};
}
std::filesystem::path u8path(std::string_view s) { return std::filesystem::path(s); }
std::string path_utf8(const std::filesystem::path& p) { return p.native(); }
FILE* fopen_utf8(const std::string& path, const char* mode) { return std::fopen(path.c_str(), mode); }
int64_t ftell64(FILE* f) { return ftello(f); }
int fseek64(FILE* f, int64_t off, int origin) { return fseeko(f, off, origin); }

uint64_t read_at(FILE* f, int64_t off, void* buf, uint64_t size) {
    if (size > uint64_t(SSIZE_MAX)) return 0;  // the game passes -1 as "everything": fread read nothing
    int fd = fileno(f);
    uint64_t done = 0;
    while (done < size) {
        ssize_t n = pread(fd, static_cast<uint8_t*>(buf) + done, size_t(size - done), off + int64_t(done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += uint64_t(n);
    }
    return done;
}

bool make_dirs(const std::string& path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

void log_line(const char* line) { std::fprintf(stderr, "%s\n", line); }

std::string default_data_root() {
    static const std::string def = [] {
        const std::string self = mac_self_exe();
        const size_t slash = self.rfind('/');
        const std::string dir = slash == std::string::npos ? std::string() : self.substr(0, slash);
        std::error_code ec;
        if (!dir.empty() && std::filesystem::is_directory(dir + "/game-build", ec)) return dir + "/data";
        if (const char* home = std::getenv("HOME"); home && *home)
            return std::string(home) + "/Library/Application Support/SuperstarsRecomp";
        return std::string(nx::game::kInfo.pc_data_root);
    }();
    return def;
}

// Where the player's data lives (saves, settings, the game set up from their files), first found:
//   1. In-process override from set_data_root()
//   2. NX_DATA_ROOT
//   3. <default_data_root()>/data_root.txt (saved custom output folder)
//   4. default_data_root()
std::string data_root() {
    std::lock_guard lk(g_data_root_mutex);
    if (g_has_data_root_override) return g_data_root_value;
    if (const char* r = std::getenv("NX_DATA_ROOT"); r && *r) return std::string(r);
    if (!g_data_root_loaded) {
        g_data_root_loaded = true;
        std::ifstream f(mac_pointer_path());
        std::string line;
        if (std::getline(f, line)) {
            line = clean_mac_root(std::move(line));
            if (!line.empty()) {
                std::error_code ec;
                const auto p = u8path(line);
                if (std::filesystem::is_directory(p, ec) || (std::filesystem::create_directories(p, ec) && !ec)) {
                    g_data_root_value = std::move(line);
                    return g_data_root_value;
                }
            }
        }
        g_data_root_value.clear();
    }
    if (!g_data_root_value.empty()) return g_data_root_value;
    return default_data_root();
}

bool set_data_root(const std::string& path) {
    const std::string cleaned = clean_mac_root(path);
    const std::string def = default_data_root();
    const std::filesystem::path ptr = mac_pointer_path();
    std::error_code ec;
    if (cleaned.empty() || mac_paths_same(cleaned, def)) {
        std::filesystem::remove(ptr, ec);
        std::lock_guard lk(g_data_root_mutex);
        g_has_data_root_override = true;
        g_data_root_loaded = true;
        g_data_root_value = def;
        return true;
    }
    const auto target = u8path(cleaned);
    if (!std::filesystem::is_directory(target, ec) && (!std::filesystem::create_directories(target, ec) || ec))
        return false;
    std::filesystem::create_directories(ptr.parent_path(), ec);
    const auto tmp = u8path(ptr.string() + ".tmp");
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) return false;
        f << cleaned << '\n';
        if (!f.flush()) return false;
    }
    std::filesystem::rename(tmp, ptr, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::lock_guard lk(g_data_root_mutex);
    g_has_data_root_override = true;
    g_data_root_loaded = true;
    g_data_root_value = cleaned;
    return true;
}

void reload_pc_settings() { linux_host::reload_player_settings(); }

std::string setting(const std::string& key) {
    std::string env = "NX_";
    for (char ch : key) env += char(std::toupper(static_cast<unsigned char>(ch)));
    const char* v = std::getenv(env.c_str());
    return v ? v : "";
}

// ---- window ---------------------------------------------------------------------------------------------------

bool headless() {
    static const bool on = std::getenv("NX_HEADLESS") != nullptr;
    return on;
}

void* create_window() {
    run_on_main([] {
        if (g_window) return;
        int w = 1280, h = 720;
        bool full = false;
        linux_host::initial_window(w, h, full);
        std::string r = setting("resolution");
        if (!r.empty()) std::sscanf(r.c_str(), "%dx%d", &w, &h);
        g_window = SDL_CreateWindow(nx::game::kInfo.title, w, h,
                                    SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_METAL |
                                        (headless() ? SDL_WINDOW_HIDDEN : 0));
        if (!g_window) {
            log_line(SDL_GetError());
            return;
        }
        if (!headless()) SDL_RaiseWindow(g_window);  // without an app bundle it does not come to the front
        if (setting("fullscreen").empty() ? full : setting("fullscreen") != "0") SDL_SetWindowFullscreen(g_window, true);
        g_view = SDL_Metal_CreateView(g_window);
        g_layer = SDL_Metal_GetLayer(g_view);
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
        g_pixel_w = uint32_t(pw), g_pixel_h = uint32_t(ph);
    });
    return g_layer;  // the Vulkan surface is made from the CAMetalLayer, from any thread
}

void release_window(void*) {}
uint64_t window_generation() { return 1; }
bool window_minimized() { return g_minimized; }

void shader_compile_progress(uint64_t, uint64_t, bool) {}
void overlay_game_interval(int interval) { overlay::game_interval(interval); }
void overlay_game_speed(double percent) { overlay::game_speed(percent); }
void overlay_presented(uint64_t now_ns) { overlay::presented(now_ns); }

void window_size(uint32_t& w, uint32_t& h) {
    if (g_window) {
        w = g_pixel_w;
        h = g_pixel_h;
        return;
    }
    int width = 1280, height = 720;
    bool fullscreen = false;
    linux_host::initial_window(width, height, fullscreen);
    const std::string resolution = setting("resolution");
    if (!resolution.empty()) std::sscanf(resolution.c_str(), "%dx%d", &width, &height);
    w = uint32_t(std::max(0, width));
    h = uint32_t(std::max(0, height));
}

void screen_size(uint32_t& w, uint32_t& h) { window_size(w, h); }
float default_render_scale() { return 1.0f; }

// ---- audio: SDL3 stream, s16 stereo 48 kHz, fed from the queue of submitted buffers ----------------------------

namespace {
struct Pending {
    const uint8_t* data;
    size_t size, pos;
    void* ctx;
};
AudioDone g_done = nullptr;
std::mutex g_audio;
std::deque<Pending> g_pending;

void SDLCALL audio_cb(void*, SDL_AudioStream* s, int additional, int) {
    uint8_t buf[4096];
    while (additional > 0) {
        int n = std::min<int>(additional, sizeof buf);
        int filled = 0;
        std::vector<void*> finished;
        {
            std::lock_guard lk(g_audio);
            while (filled < n && !g_pending.empty()) {
                Pending& p = g_pending.front();
                size_t take = std::min(size_t(n - filled), p.size - p.pos);
                std::memcpy(buf + filled, p.data + p.pos, take);
                filled += int(take);
                p.pos += take;
                if (p.pos == p.size) {
                    finished.push_back(p.ctx);
                    g_pending.pop_front();
                }
            }
        }
        if (filled < n) std::memset(buf + filled, 0, size_t(n - filled));  // underrun: silence
        SDL_PutAudioStreamData(s, buf, n);
        for (void* ctx : finished) g_done(ctx);
        additional -= n;
    }
}
}  // namespace

bool audio_open(AudioDone done, int channels) {
    g_done = done;
    // Headless test runs (and NX_MUTE set to anything but 0 or empty) are silent: no device, the callers pace
    // themselves with a timer.
    const char* mute = std::getenv("NX_MUTE");
    if (headless() || (mute && *mute && std::strcmp(mute, "0") != 0)) return false;
    SDL_AudioSpec spec{SDL_AUDIO_S16LE, channels == 6 ? 6 : 2, 48000};
    g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_cb, nullptr);
    if (!g_stream) return false;
    SDL_ResumeAudioStreamDevice(g_stream);
    return true;
}

bool audio_submit(const void* data, size_t bytes, void* ctx) {
    if (!g_stream) return false;
    std::lock_guard lk(g_audio);
    g_pending.push_back({static_cast<const uint8_t*>(data), bytes, 0, ctx});
    return true;
}

uint32_t audio_queued() {
    std::lock_guard lk(g_audio);
    return uint32_t(g_pending.size());
}

void audio_pause(bool paused) {
    if (!g_stream) return;
    if (paused)
        SDL_PauseAudioStreamDevice(g_stream);
    else
        SDL_ResumeAudioStreamDevice(g_stream);
}

// ---- Vulkan (MoltenVK through the Vulkan loader SDL finds) ------------------------------------------------------

void* vulkan_get_instance_proc_addr() {
    static void* gipa = [] {
        void* p = nullptr;
        run_on_main([&] {
            if (!SDL_Vulkan_LoadLibrary(nullptr)) {
                log_line(SDL_GetError());
                return;
            }
            p = reinterpret_cast<void*>(SDL_Vulkan_GetVkGetInstanceProcAddr());
        });
        return p;
    }();
    return gipa;
}

const char* vulkan_surface_extension() { return VK_EXT_METAL_SURFACE_EXTENSION_NAME; }

int vulkan_create_surface(void* instance, void* native_window, uint64_t* surface, void* gipa) {
    auto create = reinterpret_cast<PFN_vkCreateMetalSurfaceEXT>(
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa)(static_cast<VkInstance>(instance), "vkCreateMetalSurfaceEXT"));
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkMetalSurfaceCreateInfoEXT ci{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
    ci.pLayer = static_cast<const CAMetalLayer*>(native_window);
    VkSurfaceKHR s = VK_NULL_HANDLE;
    VkResult r = create(static_cast<VkInstance>(instance), &ci, nullptr, &s);
    *surface = reinterpret_cast<uint64_t>(s);
    return r;
}

// ---- the launcher's helpers (platform.h) ----------------------------------------------------------------------

void pick_folder(const std::string& title, const std::string& start, std::function<void(std::string)> done) {
    auto* cb = new std::function<void(std::string)>(std::move(done));
    run_on_main([cb, title, start] {
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, linux_host::g_window);
        SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, title.c_str());
        if (!start.empty()) SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_LOCATION_STRING, start.c_str());
        SDL_ShowFileDialogWithProperties(
            SDL_FILEDIALOG_OPENFOLDER,
            [](void* user, const char* const* list, int) {
                auto* f = static_cast<std::function<void(std::string)>*>(user);
                (*f)(list && list[0] ? std::string(list[0]) : std::string());
                delete f;
            },
            cb, props);
        SDL_DestroyProperties(props);
    });
}

void pick_file(const std::string& title, const std::string& filter_name, const std::string& filter_spec,
               const std::string& start, std::function<void(std::string)> done) {
    struct Ctx {
        std::function<void(std::string)> cb;
        std::string name, spec, start;
    };
    auto* ctx = new Ctx{std::move(done), filter_name, filter_spec, start};
    run_on_main([ctx, title] {
        std::string sdl_spec = ctx->spec;
        std::string cleaned;
        for (size_t i = 0; i < sdl_spec.size(); ++i) {
            if (sdl_spec[i] == '*' && i + 1 < sdl_spec.size() && sdl_spec[i + 1] == '.') {
                ++i;
                continue;
            }
            cleaned.push_back(sdl_spec[i]);
        }
        ctx->spec = cleaned;
        const SDL_DialogFileFilter filters[] = {{ctx->name.c_str(), ctx->spec.c_str()}};
        SDL_ShowOpenFileDialog(
            [](void* user, const char* const* list, int) {
                auto* c = static_cast<Ctx*>(user);
                c->cb(list && list[0] ? std::string(list[0]) : std::string());
                delete c;
            },
            ctx, linux_host::g_window, ctx->spec.empty() ? nullptr : filters, ctx->spec.empty() ? 0 : 1,
            ctx->start.empty() ? nullptr : ctx->start.c_str(), false);
    });
}

void save_file(const std::string& title, const std::string& filter_name, const std::string& filter_spec,
               const std::string& default_name, const std::string& start, std::function<void(std::string)> done) {
    struct Ctx {
        std::function<void(std::string)> cb;
        std::string name, spec, default_loc;
    };
    std::string loc;
    if (!start.empty() && !default_name.empty()) {
        loc = start;
        if (loc.back() != '/') loc.push_back('/');
        loc += default_name;
    } else if (!default_name.empty()) {
        loc = default_name;
    } else {
        loc = start;
    }
    auto* ctx = new Ctx{std::move(done), filter_name, filter_spec, std::move(loc)};
    run_on_main([ctx, title] {
        std::string sdl_spec = ctx->spec;
        std::string cleaned;
        for (size_t i = 0; i < sdl_spec.size(); ++i) {
            if (sdl_spec[i] == '*' && i + 1 < sdl_spec.size() && sdl_spec[i + 1] == '.') {
                ++i;
                continue;
            }
            cleaned.push_back(sdl_spec[i]);
        }
        ctx->spec = cleaned;
        const SDL_DialogFileFilter filters[] = {{ctx->name.c_str(), ctx->spec.c_str()}};
        SDL_ShowSaveFileDialog(
            [](void* user, const char* const* list, int) {
                auto* c = static_cast<Ctx*>(user);
                c->cb(list && list[0] ? std::string(list[0]) : std::string());
                delete c;
            },
            ctx, linux_host::g_window, ctx->spec.empty() ? nullptr : filters, ctx->spec.empty() ? 0 : 1,
            ctx->default_loc.empty() ? nullptr : ctx->default_loc.c_str());
    });
}

void pick_image(const std::function<void(std::string)>& done) {
    auto* cb = new std::function<void(std::string)>(done);
    run_on_main([cb] {
        static const SDL_DialogFileFilter filters[] = {{"Images", "jpg;jpeg;png"}};
        SDL_ShowOpenFileDialog(
            [](void* user, const char* const* list, int) {
                auto* f = static_cast<std::function<void(std::string)>*>(user);
                (*f)(list && list[0] ? std::string(list[0]) : std::string());
                delete f;
            },
            cb, linux_host::g_window, filters, 1, nullptr, false);
    });
}

void open_folder(const std::string& path) {
    if (path.rfind("http", 0) == 0) {  // (a web page)
        SDL_OpenURL(path.c_str());
        return;
    }
    make_dirs(path);
    SDL_OpenURL(("file://" + path).c_str());
}

void reveal_file(const std::string& path) {
    if (path.empty()) return;
    std::error_code ec;
    const auto p = u8path(path);
    const auto dir = std::filesystem::is_directory(p, ec) ? p : p.parent_path();
    if (!dir.empty()) open_folder(dir.string());
}

std::vector<std::string> program_args() { return g_program_args; }

bool upgrade_button_font(const std::string& out_path) {
    const std::string self = mac_self_exe();
    if (self.empty()) return false;
    const auto exe_dir = std::filesystem::path(self).parent_path();
    std::error_code ec;
    const auto script = exe_dir / "game-build" / "tools" / "fonts" / "make_button_font.py";
    if (!std::filesystem::is_regular_file(script, ec)) return false;
    const auto bundled_py = exe_dir / "game-build" / "python" / "bin" / "python3";
    const std::string py = std::filesystem::is_regular_file(bundled_py, ec) ? bundled_py.string() : std::string("python3");
    std::string base;
    for (const char* cand : {"/System/Library/Fonts/Supplemental/Arial.ttf",
                             "/System/Library/Fonts/SFNS.ttf",
                             "/Library/Fonts/Arial.ttf"}) {
        if (std::filesystem::is_regular_file(cand, ec)) {
            base = cand;
            break;
        }
    }
    if (base.empty()) return false;
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        const std::string script_s = script.string();
        char* const argv[] = {const_cast<char*>(py.c_str()), const_cast<char*>(script_s.c_str()),
                              const_cast<char*>("--base"), const_cast<char*>(base.c_str()),
                              const_cast<char*>("--out"), const_cast<char*>(out_path.c_str()), nullptr};
        execvp(py.c_str(), argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace nx::plat

// ---- crash handler and entry ----------------------------------------------------------------------------------

namespace {

void crash_handler(int sig, siginfo_t* info, void* uc) {
    if ((sig == SIGSEGV || sig == SIGBUS) && nx::plat::write_watch_fault(info->si_addr)) return;  // write_watch.cpp
    nx::log_begin_crash();
    const auto* m = static_cast<ucontext_t*>(uc)->uc_mcontext;
    Dl_info d{};
#if defined(__aarch64__)
    uint64_t pc = m->__ss.__pc;
#else
    uint64_t pc = m->__ss.__rip;
#endif
    dladdr(reinterpret_cast<void*>(pc), &d);
    nx::log("CRASH: signal %d at %s+%llx, data address %llx", sig, d.dli_fname ? d.dli_fname : "?",
            (unsigned long long)(pc - uint64_t(d.dli_fbase)), (unsigned long long)uint64_t(info->si_addr));
    nx::CPU& c = nx::current_cpu();
    nx::log("  guest lr %s  sp %llx", nx::describe(c.x[30]).c_str(), (unsigned long long)c.x[31]);
    for (int k = 0; k < 32; k += 4)
        nx::log("  x%-2d %016llx %016llx %016llx %016llx", k, (unsigned long long)c.x[k], (unsigned long long)c.x[k + 1],
                (unsigned long long)c.x[k + 2], (unsigned long long)c.x[k + 3]);
    nx::backtrace(c);
    nx::crash_recovery::spawn_crash_dialog_now();
    signal(sig, SIG_DFL);
    raise(sig);
}

void game_thread() {
    try {
        nx::boot();
    } catch (const std::exception& e) {
        nx::fatal("host exception: %s", e.what());
    }
}

}  // namespace

int main(int argc, char** argv) {
    nx::plat::g_program_args.clear();
    for (int i = 1; i < argc; ++i)
        if (argv[i]) nx::plat::g_program_args.emplace_back(argv[i]);
    for (const std::string& a : nx::plat::g_program_args)
        if (a == "--crash-dialog") return nx::crash_recovery::run_crash_dialog_process();

    struct sigaction sa{};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    nx::log("platform: macOS, SDL video driver %s", SDL_GetCurrentVideoDriver());

    nx::plat::make_dirs(nx::plat::data_root());
    nx::plat::start_memory_guard();  // before anything can grow: a leak must never freeze the machine
    nx::plat::linux_host::load_player_settings();
    nx::plat::linux_host::sample_input();

    // The game on its own thread, with a big stack (recompiled calls nest deeply); the main thread keeps Cocoa's
    // event loop.
    nx::plat::start_thread([](void*) { game_thread(); nx::plat::exit_process(0); }, nullptr, 64ull << 20);

    using namespace nx::plat;
    for (;;) {
        if (g_window) {
            const bool wanted = nx::overlay::enabled() && nx::overlay::wants_mouse();
            if (wanted && !SDL_TextInputActive(g_window)) SDL_StartTextInput(g_window);
            else if (!wanted && SDL_TextInputActive(g_window)) SDL_StopTextInput(g_window);
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT:
                nx::log("platform: quit requested (window closed / Cmd-Q)");
                exit_process(0);
            case SDL_EVENT_WINDOW_MINIMIZED:
            case SDL_EVENT_WINDOW_HIDDEN:
                g_minimized = true;
                break;
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_SHOWN:
                g_minimized = false;
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                linux_host::set_window_focused(true);
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                linux_host::set_window_focused(false);
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                g_pixel_w = uint32_t(e.window.data1), g_pixel_h = uint32_t(e.window.data2);
                break;
            default:
                linux_host::handle_event(e);
                break;
            }
        }
        std::deque<std::function<void()>> work;
        {
            std::lock_guard lk(g_main_lock);
            work.swap(g_main_work);
        }
        for (auto& fn : work) fn();
        linux_host::run_posted();
        linux_host::sample_input();
        SDL_Delay(2);
    }
}
