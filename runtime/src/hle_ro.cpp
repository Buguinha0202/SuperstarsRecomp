// nn::ro (runtime-loaded NROs). Loads pre-recompiled dynamic NROs from mps_nros.dll (or NX_NROLIB)
// matched by their 16-byte NRO0 build ID at pImage + 0x40.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <climits>
#include <dlfcn.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#if defined(__linux__)
#include <unistd.h>
#endif
#endif

#include <nx/gamelib.h>
#include <nx/runtime.h>
#include "platform.h"

namespace nx {

namespace {

constexpr uint32_t kRoNotLoaded = (2u << 9) | 22u;  // ro module 22

struct NroEntry {
    uint8_t build_id[16];
    const char* name;
    const ModuleInfo* info;
    uint64_t* base_ptr;
};

using NroTableFn = const NroEntry* (*)(const GameLibHost* host, size_t* count);

std::vector<NroEntry> g_nro_entries;
bool g_nro_lib_tried = false;

#if defined(_WIN32)
void load_nro_dll(const std::string& path, const GameLibHost* host) {
    HMODULE mod = LoadLibraryA(path.c_str());
    if (!mod) {
        log("ro: NRO library not found at %s (err %lu)", path.c_str(), (unsigned long)GetLastError());
        return;
    }
    auto fn = reinterpret_cast<NroTableFn>(GetProcAddress(mod, "nx_nro_table"));
    if (!fn) {
        log("ro: %s missing nx_nro_table export", path.c_str());
        return;
    }
    size_t n = 0;
    const NroEntry* entries = fn(host, &n);
    if (!entries || n == 0)
        fatal("The NRO code in %s was built for another version of this program. Build the game code again.", path.c_str());
    g_nro_entries.insert(g_nro_entries.end(), entries, entries + n);
    log("ro: loaded %zu pre-recompiled NROs from %s", n, path.c_str());
}
#elif defined(__linux__) || defined(__APPLE__)
void load_nro_so(const std::string& path, const GameLibHost* host) {
    void* mod = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
        log("ro: failed to dlopen NRO library %s (%s)", path.c_str(), dlerror());
        return;
    }
    auto fn = reinterpret_cast<NroTableFn>(dlsym(mod, "nx_nro_table"));
    if (!fn) {
        log("ro: %s missing nx_nro_table symbol", path.c_str());
        return;
    }
    size_t n = 0;
    const NroEntry* entries = fn(host, &n);
    if (!entries || n == 0)
        fatal("The NRO code in %s was built for another version of this program. Build the game code again.", path.c_str());
    g_nro_entries.insert(g_nro_entries.end(), entries, entries + n);
    log("ro: loaded %zu pre-recompiled NROs from %s", n, path.c_str());
}
#endif

void ensure_nro_lib() {
    if (g_nro_lib_tried) return;
    g_nro_lib_tried = true;
#if defined(_WIN32)
    static const GameLibHost host = {gamelib_layout(), call, unimpl, svc, mrs, msr, trace_sp};
    std::vector<std::string> search_dirs;
    // Prefer <data_root>/game/ (RecompLauncher / portable setup output), then fall back to the executable directory.
    if (const std::string dr = plat::data_root(); !dr.empty()) {
        std::string gd = dr;
        if (gd.back() != '\\' && gd.back() != '/') gd.push_back('\\');
        gd += "game\\";
        search_dirs.push_back(std::move(gd));
    }
    char exe[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exe, MAX_PATH)) {
        std::string dir = exe;
        size_t slash = dir.find_last_of("\\/");
        if (slash != std::string::npos) dir.resize(slash + 1);
        if (!dir.empty()) search_dirs.push_back(std::move(dir));
    }
    auto file_exists = [](const std::string& p) {
        DWORD attr = GetFileAttributesA(p.c_str());
        return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
    };
    if (const char* env = std::getenv("NX_NROLIB"); env && *env) {
        load_nro_dll(env, &host);
    } else {
        for (const std::string& dir : search_dirs) {
            const std::string p = dir + "mps_nros.dll";
            if (file_exists(p)) {
                load_nro_dll(p, &host);
                break;
            }
        }
    }
    std::vector<std::string> loaded_names;
    for (const std::string& dir : search_dirs) {
        std::vector<std::string> extras;
        WIN32_FIND_DATAA fd{};
        HANDLE h = FindFirstFileA((dir + "mps_minigames*.dll").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                    std::string fn = fd.cFileName;
                    if (std::find(loaded_names.begin(), loaded_names.end(), fn) == loaded_names.end()) {
                        loaded_names.push_back(fn);
                        extras.push_back(dir + fn);
                    }
                }
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        std::sort(extras.begin(), extras.end());
        for (const std::string& p : extras) load_nro_dll(p, &host);
    }
    if (g_nro_entries.size() > 0)
        log("ro: total pre-recompiled NROs available: %zu", g_nro_entries.size());
#elif defined(__linux__) || defined(__APPLE__)
    static const GameLibHost host = {gamelib_layout(), call, unimpl, svc, mrs, msr, trace_sp};
    std::vector<std::string> search_dirs;
    if (const std::string dr = plat::data_root(); !dr.empty()) {
        std::string gd = dr;
        if (gd.back() != '/') gd.push_back('/');
        gd += "game/";
        search_dirs.push_back(std::move(gd));
    }
#if defined(__linux__)
    char exe[4096] = {};
    const ssize_t elen = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (elen > 0) {
        std::string dir(exe, size_t(elen));
        const size_t slash = dir.find_last_of('/');
        if (slash != std::string::npos) dir.resize(slash + 1);
        if (!dir.empty()) search_dirs.push_back(std::move(dir));
    }
#elif defined(__APPLE__)
    uint32_t sz = 0;
    _NSGetExecutablePath(nullptr, &sz);
    if (sz > 0) {
        std::string buf(sz, '\0');
        if (_NSGetExecutablePath(buf.data(), &sz) == 0) {
            buf.resize(std::strlen(buf.c_str()));
            char real[PATH_MAX];
            std::string dir = realpath(buf.c_str(), real) ? std::string(real) : buf;
            const size_t slash = dir.find_last_of('/');
            if (slash != std::string::npos) dir.resize(slash + 1);
            if (!dir.empty()) search_dirs.push_back(std::move(dir));
        }
    }
#endif
#if defined(__APPLE__)
    constexpr const char* kNroExt = ".dylib";
    constexpr const char* kNroLib1 = "libmps_nros.dylib";
    constexpr const char* kNroLib2 = "mps_nros.dylib";
#else
    constexpr const char* kNroExt = ".so";
    constexpr const char* kNroLib1 = "libmps_nros.so";
    constexpr const char* kNroLib2 = "mps_nros.so";
#endif
    auto is_regular = [](const std::string& p) {
        std::error_code ec;
        return std::filesystem::is_regular_file(p, ec);
    };
    if (const char* env = std::getenv("NX_NROLIB"); env && *env) {
        load_nro_so(env, &host);
    } else {
        for (const std::string& dir : search_dirs) {
            const std::string p1 = dir + kNroLib1;
            const std::string p2 = dir + kNroLib2;
            if (is_regular(p1)) {
                load_nro_so(p1, &host);
                break;
            }
            if (is_regular(p2)) {
                load_nro_so(p2, &host);
                break;
            }
        }
    }
    std::vector<std::string> loaded_names;
    for (const std::string& dir : search_dirs) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) continue;
        std::vector<std::string> extras;
        for (const auto& e : std::filesystem::directory_iterator(dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const std::string fn = e.path().filename().string();
            if ((fn.rfind("libmps_minigames", 0) == 0 || fn.rfind("mps_minigames", 0) == 0) &&
                e.path().extension() == kNroExt) {
                if (std::find(loaded_names.begin(), loaded_names.end(), fn) == loaded_names.end()) {
                    loaded_names.push_back(fn);
                    extras.push_back(e.path().string());
                }
            }
        }
        std::sort(extras.begin(), extras.end());
        for (const std::string& p : extras) load_nro_so(p, &host);
    }
    if (!g_nro_entries.empty())
        log("ro: total pre-recompiled NROs available: %zu", g_nro_entries.size());
#endif
}

std::string hex16(const uint8_t* b) {
    char out[33];
    for (int i = 0; i < 16; i++) std::snprintf(out + i * 2, 3, "%02x", b[i]);
    out[32] = 0;
    return out;
}

void ro_ok(CPU& c) { c.x[0] = 0; }

void GetBufferSize(CPU& c) {  // (size_t* out, const void* nro)
    uint64_t out_ptr = c.x[0];
    uint64_t nro_ptr = c.x[1];
    uint64_t bss = 0x1000;
    if (nro_ptr && std::memcmp(reinterpret_cast<const void*>(nro_ptr + 0x10), "NRO0", 4) == 0) {
        uint32_t bss_sz = ld<uint32_t>(nro_ptr + 0x38);
        bss = (uint64_t(bss_sz) + 0xFFF) & ~0xFFFull;
        if (bss < 0x1000) bss = 0x1000;
    }
    if (out_ptr) st<uint64_t>(out_ptr, bss);
    c.x[0] = 0;
}

void LoadModule(CPU& c) {  // (Module* out, const void* pImage, void* pBuffer, size_t bufferSize, int flag, bool isRelocate)
    uint64_t out_mod = c.x[0];
    uint64_t p_image = c.x[1];
    ensure_nro_lib();

    if (!p_image || std::memcmp(reinterpret_cast<const void*>(p_image + 0x10), "NRO0", 4) != 0) {
        log("nn::ro::LoadModule: invalid NRO header at %llx", (unsigned long long)p_image);
        c.x[0] = kRoNotLoaded;
        return;
    }

    uint32_t nro_size = ld<uint32_t>(p_image + 0x18);
    const uint8_t* bid = reinterpret_cast<const uint8_t*>(p_image + 0x40);
    for (const NroEntry& entry : g_nro_entries) {
        if (std::memcmp(entry.build_id, bid, 16) == 0) {
            uint64_t base = load_dynamic_module(c, entry.info, entry.base_ptr, p_image, nro_size);
            if (out_mod) {
                // Store loaded base in Module struct (nn::ro::Module is 0x30 bytes: state + opaque ptrs).
                std::memset(reinterpret_cast<void*>(out_mod), 0, 0x30);
                st<uint32_t>(out_mod, 1);  // State_Loaded
                st<uint64_t>(out_mod + 8, base);
            }
            c.x[0] = 0;
            return;
        }
    }

    log("nn::ro::LoadModule: NRO build_id %s (size %#x) not in mps_nros.dll; reporting failure",
        hex16(bid).c_str(), nro_size);
    c.x[0] = kRoNotLoaded;
}

void UnloadModule(CPU& c) {  // (Module* mod)
    uint64_t mod_ptr = c.x[0];
    if (mod_ptr) {
        uint64_t base = ld<uint64_t>(mod_ptr + 8);
        if (base) unload_dynamic_module(c, base);
        st<uint32_t>(mod_ptr, 0);
        st<uint64_t>(mod_ptr + 8, 0);
    }
    c.x[0] = 0;
}

}  // namespace

NX_HLE("_ZN2nn2ro10InitializeEv", ro_ok);
NX_HLE("_ZN2nn2ro8FinalizeEv", ro_ok);
NX_HLE("_ZN2nn2ro18RegisterModuleInfoEPNS0_16RegistrationInfoEPKv", ro_ok);
NX_HLE("_ZN2nn2ro20UnregisterModuleInfoEPNS0_16RegistrationInfoE", ro_ok);
NX_HLE("_ZN2nn2ro13GetBufferSizeEPmPKv", GetBufferSize);
NX_HLE("_ZN2nn2ro10LoadModuleEPNS0_6ModuleEPKvPvmib", LoadModule);
NX_HLE("_ZN2nn2ro12UnloadModuleEPNS0_6ModuleE", UnloadModule);

}  // namespace nx
