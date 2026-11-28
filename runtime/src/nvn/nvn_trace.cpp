// NVN entry points (docs/NVN.md, phases N2-N3).
//
// The game links one NVN symbol, nvnBootstrapLoader, and asks it for nvnDeviceGetProcAddress; every other NVN
// function is then fetched by name, the same shape as vkGetInstanceProcAddr. Both are HLE here. For each name:
//   - one we implement (an NX_HLE with the NVN name): our function;
//   - a builder or state object proc (pure struct setters/getters): the SDK driver's own, recompiled (see nvn.h);
//   - anything else: a tracing stub that records the call and returns a neutral value, so the trace goes as far
//     as it can.
// The trace is <data root>/nvn_trace.txt: one line per call (the first kFullCalls of each proc), each proc's
// driver address ("# real"), and a count per proc at exit.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <string>

#include "nvn.h"
#include "kernel.h"
#include "platform.h"

namespace nx {

namespace {

constexpr uint32_t kFullCalls = 32;  // calls of one proc traced with their arguments

std::mutex g_lock;
FILE* g_trace_file = nullptr;
std::map<std::string, uint64_t> g_calls;  // proc -> calls
std::map<std::string, bool> g_resolution_builder_seen;
std::atomic<uint64_t> g_seq{0};

std::string guest_str(uint64_t addr) {
    if (!addr) return "(null)";
    return std::string(reinterpret_cast<const char*>(addr), strnlen(reinterpret_cast<const char*>(addr), 256));
}

void write_line(const char* line) {  // g_lock held
    if (!g_trace_file) {
        g_trace_file = plat::fopen_utf8(plat::data_root() + "/nvn_trace.txt", "w");
        std::atexit([] {
            std::lock_guard lk(g_lock);
            if (!g_trace_file) return;
            std::fprintf(g_trace_file, "\n# calls per proc\n");
            for (auto& [name, n] : g_calls) std::fprintf(g_trace_file, "%10llu %s\n", (unsigned long long)n, name.c_str());
            std::fclose(g_trace_file);
            g_trace_file = nullptr;
        });
    }
    if (g_trace_file) {
        std::fputs(line, g_trace_file);
        std::fputc('\n', g_trace_file);
        std::fflush(g_trace_file);
    }
}

// A proc we do not implement yet: record it, return 0 except for the ones whose 0 means "failed" to the game.
void trace_stub(CPU& c) {
    const char* name = hle_current_name();
    uint64_t n, seq = g_seq++;
    {
        std::lock_guard lk(g_lock);
        n = ++g_calls[name];
        if (n <= kFullCalls) {
            char line[512];
            std::snprintf(line, sizeof line, "%8llu %s(%llx, %llx, %llx, %llx, %llx, %llx) lr %s", (unsigned long long)seq,
                          name, (unsigned long long)c.x[0], (unsigned long long)c.x[1], (unsigned long long)c.x[2],
                          (unsigned long long)c.x[3], (unsigned long long)c.x[4], (unsigned long long)c.x[5],
                          describe(c.x[30]).c_str());
            write_line(line);
        }
    }
    if (n == 1) log("nvn: first call of %s (lr %s)", name, describe(c.x[30]).c_str());
    // Initialize functions return NVNboolean: false would make the engine give up at the first object.
    c.x[0] = std::strstr(name, "Initialize") ? 1 : 0;
}

// Trace the title-side texture size setters when locating a game's native render-resolution controls.
// These NVN procs normally go straight into the SDK driver, so the ordinary call trace cannot show
// their guest callsites. Keep this opt-in and limit it to large 16:9 / shadow-sized images.
void trace_texture_builder_size(CPU& c) {
    const char* proc = hle_current_name();
    const uint64_t builder = c.x[0];
    const uint64_t args[] = {c.x[0], c.x[1], c.x[2], c.x[3]};
    const uint64_t caller = c.x[30];
    const uint64_t real = nvn::real_proc(c, proc);
    if (!real) {
        log("resolution builder: driver proc %s is unavailable", proc);
        c.x[0] = 0;
        return;
    }
    switch (std::strstr(proc, "SetSize1D") ? 1 : std::strstr(proc, "SetSize2D") ? 2 :
            std::strstr(proc, "SetSize3D") ? 3 : std::strstr(proc, "SetWidth") ||
            std::strstr(proc, "SetHeight") ? 1 : 0) {
        case 1: nvn::guest_call(c, real, {args[0], args[1]}); break;
        case 2: nvn::guest_call(c, real, {args[0], args[1], args[2]}); break;
        case 3: nvn::guest_call(c, real, {args[0], args[1], args[2], args[3]}); break;
        default: c.x[0] = 0; return;
    }

    static const bool enabled = std::getenv("NX_TRACE_RESOLUTION_BUILDERS") != nullptr;
    if (!enabled) return;
    const uint32_t width = uint32_t(nvn::driver(c, "nvnTextureBuilderGetWidth", {builder}));
    const uint32_t height = uint32_t(nvn::driver(c, "nvnTextureBuilderGetHeight", {builder}));
    if (width < 960 || height < 540) return;
    const uint64_t flags = nvn::driver(c, "nvnTextureBuilderGetFlags", {builder});
    const uint64_t target = nvn::driver(c, "nvnTextureBuilderGetTarget", {builder});
    const uint64_t format = nvn::driver(c, "nvnTextureBuilderGetFormat", {builder});
    const bool wide = uint64_t(width) * 9 >= uint64_t(height) * 16 - 16 &&
                      uint64_t(width) * 9 <= uint64_t(height) * 16 + 16;
    const bool square = width == height && width >= 1024;
    if ((!wide && !square) || target != 1) return;

    char key[128];
    std::snprintf(key, sizeof key, "%s:%llx:%u:%u:%llx:%llx", proc, (unsigned long long)caller,
                  width, height, (unsigned long long)flags, (unsigned long long)format);
    {
        std::lock_guard lk(g_lock);
        if (g_resolution_builder_seen[key]) return;
        g_resolution_builder_seen[key] = true;
    }

    log("resolution builder: %s %llx -> %ux%u flags %#llx target %llu format %#llx lr %s",
        proc, (unsigned long long)builder, width, height, (unsigned long long)flags,
        (unsigned long long)target, (unsigned long long)format, describe(caller).c_str());
    nx::backtrace(c);
}

// Builders, state objects and texture views only store and return fields: the driver's own code serves them.
bool driver_serves(const std::string& name) {
    static const std::regex pure(
        "nvn(\\w+Builder\\w+|(Blend|Color|DepthStencil|Multisample|Polygon|VertexAttrib|VertexStream|ChannelMask)"
        "State\\w+|TextureView\\w+)");
    return std::regex_match(name, pure) && !std::getenv("NX_NVN_NO_DRIVER");
}

uint64_t proc_address(CPU& c, const std::string& name) {
    if (name.empty()) return 0;
    static const bool note_all = std::getenv("NX_NVN_REAL") != nullptr;  // record every proc's driver address
    if (note_all) nvn::real_proc(c, name.c_str());
    if (std::getenv("NX_TRACE_RESOLUTION_BUILDERS") &&
        (name == "nvnTextureBuilderSetWidth" || name == "nvnTextureBuilderSetHeight" ||
         name == "nvnTextureBuilderSetSize1D" || name == "nvnTextureBuilderSetSize2D" ||
         name == "nvnTextureBuilderSetSize3D"))
        return hle_address(name.c_str());
    if (hle_lookup(name.c_str())) return hle_address(name.c_str());
    if (driver_serves(name))
        if (uint64_t real = nvn::real_proc(c, name.c_str())) return real;
    return hle_address_or(name.c_str(), trace_stub);
}

// PFNNVNGENERICFUNCPROC nvnBootstrapLoader(const char* name)
void nvn_bootstrap_loader(CPU& c) {
    std::string name = guest_str(c.x[0]);
    log("nvnBootstrapLoader(%s)", name.c_str());
    {
        std::lock_guard lk(g_lock);
        write_line(("# nvnBootstrapLoader(" + name + ")").c_str());
    }
    c.x[0] = proc_address(c, name);
}

// PFNNVNGENERICFUNCPROC nvnDeviceGetProcAddress(const NVNdevice* device, const char* name)
void nvn_device_get_proc_address(CPU& c) {
    std::string name = guest_str(c.x[1]);
    if (g_trace) log("nvnDeviceGetProcAddress(%llx, %s)", (unsigned long long)c.x[0], name.c_str());
    c.x[0] = proc_address(c, name);
}

void nvn_noop_stub(CPU&) {}

}  // namespace

NX_HLE("nvnBootstrapLoader", nvn_bootstrap_loader);
NX_HLE("nvnDeviceGetProcAddress", nvn_device_get_proc_address);
NX_HLE("nvnTextureBuilderSetWidth", trace_texture_builder_size);
NX_HLE("nvnTextureBuilderSetHeight", trace_texture_builder_size);
NX_HLE("nvnTextureBuilderSetSize1D", trace_texture_builder_size);
NX_HLE("nvnTextureBuilderSetSize2D", trace_texture_builder_size);
NX_HLE("nvnTextureBuilderSetSize3D", trace_texture_builder_size);
// High-frequency debug label / marker no-ops: bypass trace_stub's global mutex + map lookup.
NX_HLE("nvnMemoryPoolSetDebugLabel", nvn_noop_stub);
NX_HLE("nvnBufferSetDebugLabel", nvn_noop_stub);
NX_HLE("nvnTextureSetDebugLabel", nvn_noop_stub);
NX_HLE("nvnSamplerSetDebugLabel", nvn_noop_stub);
NX_HLE("nvnProgramSetDebugLabel", nvn_noop_stub);
NX_HLE("nvnQueueSetDebugLabel", nvn_noop_stub);
NX_HLE("nvnCommandBufferSetDebugLabel", nvn_noop_stub);
NX_HLE("nvnCommandBufferPushDebugGroup", nvn_noop_stub);
NX_HLE("nvnCommandBufferPushDebugGroupDynamic", nvn_noop_stub);
NX_HLE("nvnCommandBufferPushDebugGroupStatic", nvn_noop_stub);
NX_HLE("nvnCommandBufferPopDebugGroup", nvn_noop_stub);
NX_HLE("nvnCommandBufferPopDebugGroupId", nvn_noop_stub);
NX_HLE("nvnCommandBufferInsertDebugMarker", nvn_noop_stub);
NX_HLE("nvnCommandBufferInsertDebugMarkerDynamic", nvn_noop_stub);
NX_HLE("nvnCommandBufferInsertDebugMarkerStatic", nvn_noop_stub);
NX_HLE("nvnDeviceRegisterFastClearColor", nvn_noop_stub);
NX_HLE("nvnDeviceRegisterFastClearColori", nvn_noop_stub);
NX_HLE("nvnDeviceRegisterFastClearColorui", nvn_noop_stub);

namespace nvn {

uint64_t guest_call(CPU& c, uint64_t fn, std::initializer_list<uint64_t> args) {
    uint64_t saved[31];
    std::memcpy(saved, c.x, sizeof saved);
    size_t k = 0;
    for (uint64_t a : args) c.x[k++] = a;
    call(c, fn);
    uint64_t r = c.x[0];
    std::memcpy(c.x, saved, sizeof saved);
    return r;
}

float guest_call_f(CPU& c, uint64_t fn, std::initializer_list<uint64_t> args) {
    uint64_t saved[31];
    std::memcpy(saved, c.x, sizeof saved);
    V128 v0 = c.v[0];
    size_t k = 0;
    for (uint64_t a : args) c.x[k++] = a;
    call(c, fn);
    float r = c.v[0].f32[0];
    std::memcpy(c.x, saved, sizeof saved);
    c.v[0] = v0;
    return r;
}

uint64_t scratch(CPU&, size_t size) {
    thread_local uint64_t page = 0;
    if (!page) page = kernel_alloc(0x1000);
    if (size > 0x1000) fatal("nvn scratch: %zu bytes asked", size);
    return page;
}

uint64_t real_proc(CPU& c, const char* name) {
    // Fast lock-free thread-local cache keyed by string content (owned_key points into persistent std::map keys).
    struct FastEntry {
        const char* key = nullptr;
        uint64_t addr = 0;
    };
    thread_local FastEntry t_fast[256];
    uint64_t h = 0xCBF29CE484222325ull;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name); *p; ++p)
        h = (h ^ *p) * 0x100000001B3ull;
    const size_t slot = size_t(h ^ (h >> 16)) & 255;
    if (t_fast[slot].key && std::strcmp(t_fast[slot].key, name) == 0) return t_fast[slot].addr;
    static std::mutex lock;
    static std::map<std::string, uint64_t> cache;
    {
        std::lock_guard lk(lock);
        auto it = cache.find(name);
        if (it != cache.end()) {
            t_fast[slot] = {it->first.c_str(), it->second};
            return it->second;
        }
    }
    static uint64_t loader = find_symbol("nvnBootstrapLoader");  // the sdk's export (imports are HLE)
    static uint64_t scratch = kernel_alloc(0x1000);
    uint64_t real = 0;
    size_t len = std::strlen(name);
    if (loader && len < 0x1000) {
        std::lock_guard lk(lock);  // one scratch buffer
        std::memcpy(reinterpret_cast<void*>(scratch), name, len + 1);
        real = guest_call(c, loader, {scratch});
        auto [it, _] = cache.emplace(name, real);
        it->second = real;
        if (real) t_fast[slot] = {it->first.c_str(), real};
    }
    {
        std::lock_guard lk(g_lock);
        write_line(("# real " + std::string(name) + " = " + describe(real)).c_str());
    }
    return real;
}

ObjectsLock& objects_lock() {
    static ObjectsLock m;
    return m;
}

std::atomic<uint64_t> g_deferred_count{0};

std::vector<std::pair<uint64_t, std::unique_ptr<Object>>>& deferred_objects() {  // (epoch when retired, object)
    static std::vector<std::pair<uint64_t, std::unique_ptr<Object>>> v;
    return v;
}

void defer_object(std::unique_ptr<Object> o) {
    deferred_objects().push_back({current_epoch(), std::move(o)});
    g_deferred_count.fetch_add(1, std::memory_order_release);
}

void drain_objects() {
    if (!g_deferred_count.load(std::memory_order_acquire) && !has_pending_incarnations()) return;
    // Only what no replay can name any more: retired at or before the last replay's mark (nvn_incarnation.cpp). A
    // later submit's lists were recorded after that, so they cannot mean those objects.
    std::vector<std::unique_ptr<Object>> dead;
    {
        std::lock_guard lk(objects_lock());
        uint64_t upto = replay_floor();
        auto& all = deferred_objects();
        size_t keep = 0;
        for (auto& [epoch, o] : all) {
            if (epoch <= upto)
                dead.push_back(std::move(o));
            else
                all[keep++] = {epoch, std::move(o)};
        }
        all.resize(keep);
        g_deferred_count.store(keep, std::memory_order_release);
        purge_incarnations(upto);  // the records point at objects freed here
    }
}  // destructors run here, outside the lock (a Texture's takes the graveyard lock)

std::unordered_map<uint64_t, std::unique_ptr<Object>>& objects() {
    static std::unordered_map<uint64_t, std::unique_ptr<Object>> m;
    return m;
}

}  // namespace nvn

}  // namespace nx
