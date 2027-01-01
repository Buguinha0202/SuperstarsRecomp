// Module loader and dynamic linker (what rtld does on Horizon), indirect-call dispatch and HLE thunks.
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nx/game.h>
#include <nx/runtime.h>

#include "async_log.h"
#include "crash_diagnostics.h"
#include "crash_recovery.h"
#include "frametrace.h"
#include "kernel.h"
#include "mps_guards.h"
#include "nvn/nvn_ultrawide.h"
#include "nvn/nvn_vk.h"
#include "overlay/overlay.h"
#include "platform.h"
#include "recomp_achievements.h"

namespace nx {

bool g_trace = false;
std::atomic<uint64_t> g_frame{0};

namespace {

std::once_flag g_log_init_once;
FILE* g_log_file = nullptr;
AsyncLogger* g_async_log = nullptr;

std::vector<LoadedModule> g_modules;
std::unordered_map<std::string, uint64_t> g_exports;

struct Thunk {
    std::string name;
    HleFn fn;
};
std::vector<Thunk> g_thunks;
std::unordered_map<std::string, uint64_t> g_thunk_by_name;

std::unordered_map<std::string, HleFn>& registry() {
    static std::unordered_map<std::string, HleFn> r;
    return r;
}

thread_local const char* t_missing_name = nullptr;

bool g_uw_cull_active = false;
std::array<uint64_t, 4> g_uw_cull_wrappers{};
size_t g_uw_cull_wrapper_count = 0;
uint64_t g_uw_cull_job = 0;
uint64_t g_uw_cull_effect_lr = 0;
uint64_t g_mps_px_set_kinematic_target = 0;
uint64_t g_mps_rb_set_kinematic_lr = 0;
uint64_t g_mps_get_bone_translation = 0;
uint64_t g_mps_connect_internet_run = 0;
uint64_t g_mps_connect_internet_yield = 0;
uint64_t g_mps_game_work_got = 0;
uint64_t g_mps_save_data_mgr_got = 0;
uint32_t g_mps_ach_offset = 0;
uint32_t g_mps_bgm_offset = 0;
bool g_mps_ach_ready = false;
bool g_mps_ach_baseline = false;
uint64_t g_mps_last_sd = 0;
uint64_t g_mps_last_ach = 0;
uint8_t g_mps_last_bgm = 0;

bool is_guest_heap(uint64_t addr, uint64_t size = 8) {
    const uint64_t end = kHeapBase + heap_size();
    return addr >= kHeapBase && addr + size <= end;
}

bool is_guest_ptr(uint64_t addr, uint64_t size = 8) {
    if (!addr) return false;
    return is_guest_heap(addr, size) || module_at(addr) != nullptr;
}

bool decode_adrp(uint32_t insn, uint64_t pc_off, uint64_t& out_page, int& out_rd) {
    if ((insn & 0x9F000000u) != 0x90000000u) return false;
    const uint32_t immlo = (insn >> 29) & 0x3u;
    const uint32_t immhi = (insn >> 5) & 0x7FFFFu;
    int64_t imm = int64_t((immhi << 2) | immlo);
    if (imm & (1ll << 20)) imm -= (1ll << 21);
    out_page = (pc_off & ~0xFFFull) + uint64_t(imm << 12);
    out_rd = int(insn & 0x1Fu);
    return true;
}

bool scan_adrp_ldr_x(uint64_t base, uint64_t fn_off, uint64_t max_bytes, uint64_t& out_got_addr) {
    for (uint64_t d = 0; d + 8 <= max_bytes; d += 4) {
        const uint32_t i0 = ld<uint32_t>(base + fn_off + d);
        const uint32_t i1 = ld<uint32_t>(base + fn_off + d + 4);
        uint64_t page = 0;
        int rd = -1;
        if (!decode_adrp(i0, fn_off + d, page, rd)) continue;
        // ldr xN, [xM, #imm12*8] where xM == rd
        if ((i1 & 0xFFC00000u) == 0xF9400000u) {
            const int rn = int((i1 >> 5) & 0x1Fu);
            if (rn == rd) {
                const uint64_t imm = uint64_t((i1 >> 10) & 0xFFFu) * 8ull;
                out_got_addr = base + page + imm;
                return true;
            }
        }
    }
    return false;
}

bool scan_ldrb_offset(uint64_t base, uint64_t fn_off, uint64_t max_bytes, uint32_t& out_off) {
    for (uint64_t d = 0; d + 4 <= max_bytes; d += 4) {
        const uint32_t insn = ld<uint32_t>(base + fn_off + d);
        if ((insn & 0xFFC00000u) == 0x39400000u) {
            const uint32_t imm = (insn >> 10) & 0xFFFu;
            if (imm >= 0x400u && imm < 0x1000u) {
                out_off = imm;
                return true;
            }
        }
    }
    return false;
}

bool scan_ldr_w_high_offset(uint64_t base, uint64_t fn_off, uint64_t max_bytes, uint32_t& out_off) {
    for (uint64_t d = 0; d + 4 <= max_bytes; d += 4) {
        const uint32_t insn = ld<uint32_t>(base + fn_off + d);
        if ((insn & 0xFFC00000u) == 0xB9400000u) {
            const uint32_t imm = ((insn >> 10) & 0xFFFu) * 4u;
            if (imm >= 0x800u && imm < 0x4000u) {
                out_off = imm;
                return true;
            }
        }
    }
    return false;
}

void init_mps_achievement_hooks() {
    g_mps_ach_ready = false;
    g_mps_ach_baseline = false;
    g_mps_last_sd = 0;
    g_mps_last_ach = 0;
    g_mps_last_bgm = 0;
    if (!game::kInfo.id || std::strcmp(game::kInfo.id, "mps") != 0) return;

    const LoadedModule* main_lm = nullptr;
    for (const LoadedModule& lm : g_modules) {
        if (lm.info && lm.info->name && std::strcmp(lm.info->name, "main") == 0) {
            main_lm = &lm;
            break;
        }
    }
    if (!main_lm || !main_lm->info) return;
    const uint64_t base = main_lm->base;

    const uint64_t load_user = find_symbol("_ZN2hs8GameWork13LoadUserParamEv");
    const uint64_t on_flag_ach =
        find_symbol("_ZN2hs9UnlockMgr13OnFlagAchieveENS_12GW_PLAYER_IDENS_6unlock17UnlockFlagAchieveE");
    const uint64_t unlock_bgm = find_symbol("_ZN2hs11SaveDataMgr17UnlockOriginalBgmEiNS_11GW_BOARD_NOE");
    if (!load_user || !on_flag_ach || !unlock_bgm) {
        log("achievements: MPS symbols missing (load_user=%llx on_ach=%llx unlock_bgm=%llx)",
            (unsigned long long)load_user, (unsigned long long)on_flag_ach, (unsigned long long)unlock_bgm);
        return;
    }

    uint64_t sdm_got = 0;
    uint64_t gw_got = 0;
    uint32_t ach_off = 0;
    uint32_t bgm_off = 0;
    const bool ok_sdm = scan_adrp_ldr_x(base, load_user - base, 0x80, sdm_got);
    const bool ok_gw = scan_adrp_ldr_x(base, on_flag_ach - base, 0xC0, gw_got);
    const bool ok_ach = scan_ldr_w_high_offset(base, on_flag_ach - base, 0xE0, ach_off);
    const bool ok_bgm = scan_ldrb_offset(base, unlock_bgm - base, 0x20, bgm_off);
    if (!ok_sdm || !ok_gw || !ok_ach || !ok_bgm) {
        log("achievements: MPS pattern scan failed (sdm=%d gw=%d ach=%d bgm=%d)",
            int(ok_sdm), int(ok_gw), int(ok_ach), int(ok_bgm));
        return;
    }

    g_mps_save_data_mgr_got = sdm_got;
    g_mps_game_work_got = gw_got;
    g_mps_ach_offset = ach_off;
    g_mps_bgm_offset = bgm_off;
    g_mps_ach_ready = true;
    log("achievements: MPS hooks ready (gw_got=main+%llx sdm_got=main+%llx ach=+0x%x bgm=+0x%x)",
        (unsigned long long)(gw_got - base), (unsigned long long)(sdm_got - base), ach_off, bgm_off);
}

bool is_guest_vol(uint64_t vol) {
    if (!vol) return false;
    const uint64_t heap_end = kHeapBase + heap_size();
    return (vol >= kHeapBase && vol + 0xe4 <= heap_end) || (module_at(vol) != nullptr);
}

void init_mps_uw_culling() {
    if (!game::kInfo.id || std::strcmp(game::kInfo.id, "mps") != 0 || !nvn::uw_on()) return;
    const uint64_t vv_test = find_symbol("_ZNK2nn3g3d10ViewVolume16TestIntersectionERKNS0_6SphereE");
    if (!vv_test) return;

    const LoadedModule* main_lm = nullptr;
    for (const LoadedModule& lm : g_modules) {
        if (lm.info && lm.info->name && std::strcmp(lm.info->name, "main") == 0) {
            main_lm = &lm;
            break;
        }
    }
    if (!main_lm || !main_lm->info || !main_lm->table) return;

    const ModuleInfo* mi = main_lm->info;
    const uint64_t base = main_lm->base;
    const uint64_t text_end = mi->text + mi->text_size;
    auto find_enclosing_fn = [&](uint64_t call_off) -> uint64_t {
        const uint64_t min_off = std::max(mi->text, call_off > 0x400 ? call_off - 0x400 : mi->text);
        for (uint64_t p = call_off; p >= min_off; p -= 4) {
            if (main_lm->table[p >> 2] != nullptr) return p;
            if (p < 4) break;
        }
        return UINT64_MAX;
    };

    g_uw_cull_wrapper_count = 0;
    g_uw_cull_job = 0;
    g_uw_cull_effect_lr = 0;

    for (uint64_t pc_off = mi->text; pc_off + 4 <= text_end; pc_off += 4) {
        const uint32_t insn = ld<uint32_t>(base + pc_off);
        if ((insn & 0xFC000000u) != 0x94000000u) continue;
        const int32_t imm26 = int32_t(insn << 6) >> 6;
        const uint64_t dst = base + pc_off + int64_t(imm26) * 4;
        if (dst != vv_test) continue;

        const uint64_t fn_off = find_enclosing_fn(pc_off);
        if (fn_off == UINT64_MAX) continue;

        bool has_blr = false;
        uint64_t last_blr_off = 0;
        for (uint64_t p = fn_off; p < pc_off; p += 4) {
            const uint32_t i2 = ld<uint32_t>(base + p);
            if ((i2 & 0xFFFFFC1Fu) == 0xD63F0000u) {
                has_blr = true;
                last_blr_off = p;
            }
        }

        const uint64_t delta = pc_off - fn_off;
        if (!has_blr && delta < 0x80) {
            const uint64_t fn_addr = base + fn_off;
            bool dup = false;
            for (size_t i = 0; i < g_uw_cull_wrapper_count; ++i)
                if (g_uw_cull_wrappers[i] == fn_addr) dup = true;
            if (!dup && g_uw_cull_wrapper_count < g_uw_cull_wrappers.size())
                g_uw_cull_wrappers[g_uw_cull_wrapper_count++] = fn_addr;
        } else if (has_blr && delta < 0xA0) {
            g_uw_cull_effect_lr = base + last_blr_off + 4;
        } else if (!has_blr && delta >= 0xA0) {
            const uint64_t culler_addr = base + fn_off;
            for (uint64_t q = mi->text; q + 4 <= text_end; q += 4) {
                const uint32_t qi = ld<uint32_t>(base + q);
                if ((qi & 0xFC000000u) != 0x94000000u) continue;
                const int32_t qimm = int32_t(qi << 6) >> 6;
                const uint64_t qdst = base + q + int64_t(qimm) * 4;
                if (qdst != culler_addr) continue;
                const uint64_t job_off = find_enclosing_fn(q);
                if (job_off != UINT64_MAX) {
                    g_uw_cull_job = base + job_off;
                    break;
                }
            }
        }
    }

    g_uw_cull_active = (g_uw_cull_wrapper_count > 0 || g_uw_cull_job != 0 || g_uw_cull_effect_lr != 0);
    log("nvn: ultrawide: MPS frustum hooks: %zu wrappers, job=%llx, effect_lr=%llx",
        g_uw_cull_wrapper_count, (unsigned long long)g_uw_cull_job, (unsigned long long)g_uw_cull_effect_lr);
}

void init_mps_physx_guards() {
    if (!game::kInfo.id || std::strcmp(game::kInfo.id, "mps") != 0) return;

    const LoadedModule* main_lm = nullptr;
    for (const LoadedModule& lm : g_modules) {
        if (lm.info && lm.info->name && std::strcmp(lm.info->name, "main") == 0) {
            main_lm = &lm;
            break;
        }
    }
    if (!main_lm || !main_lm->info || !main_lm->table) return;

    const ModuleInfo* mi = main_lm->info;
    const uint64_t base = main_lm->base;
    const uint64_t text_end = mi->text + mi->text_size;
    auto find_enclosing_fn = [&](uint64_t call_off) -> uint64_t {
        const uint64_t min_off = std::max(mi->text, call_off > 0x1000 ? call_off - 0x1000 : mi->text);
        for (uint64_t p = call_off; p >= min_off; p -= 4) {
            if (main_lm->table[p >> 2] != nullptr) return p;
            if (p < 4) break;
        }
        return UINT64_MAX;
    };

    g_mps_px_set_kinematic_target = 0;
    g_mps_rb_set_kinematic_lr = 0;

    // Scan 1: Scb::Body::setKinematicTarget loads *(float*)(mScene + 0x2210) right after ldr x0, [x19].
    uint64_t scb_set_kt = 0;
    for (uint64_t pc_off = mi->text; pc_off + 4 <= text_end; pc_off += 4) {
        const uint32_t insn = ld<uint32_t>(base + pc_off);
        if ((insn & 0xFFFFFFE0u) != 0xBD621000u) continue;
        bool has_ldr_x0_x19 = false;
        for (uint64_t back = 4; back <= 12 && pc_off >= mi->text + back; back += 4) {
            if (ld<uint32_t>(base + pc_off - back) == 0xF9400260u) {
                has_ldr_x0_x19 = true;
                break;
            }
        }
        if (!has_ldr_x0_x19) continue;
        const uint64_t fn_off = find_enclosing_fn(pc_off);
        if (fn_off != UINT64_MAX) {
            scb_set_kt = base + fn_off;
            break;
        }
    }

    // Scan 2: NpRigidDynamic::setKinematicTarget calls bl <scb_set_kt> right after add x0, x19, #0x60.
    if (scb_set_kt != 0) {
        for (uint64_t pc_off = mi->text; pc_off + 4 <= text_end; pc_off += 4) {
            const uint32_t insn = ld<uint32_t>(base + pc_off);
            if ((insn & 0xFC000000u) != 0x94000000u) continue;
            const int32_t imm26 = int32_t(insn << 6) >> 6;
            const uint64_t dst = base + pc_off + int64_t(imm26) * 4;
            if (dst != scb_set_kt) continue;
            bool has_add_x0_x19_60 = false;
            for (uint64_t back = 4; back <= 48 && pc_off >= mi->text + back; back += 4) {
                if (ld<uint32_t>(base + pc_off - back) == 0x91018260u) {
                    has_add_x0_x19_60 = true;
                    break;
                }
            }
            if (!has_add_x0_x19_60) continue;
            const uint64_t fn_off = find_enclosing_fn(pc_off);
            if (fn_off != UINT64_MAX) {
                g_mps_px_set_kinematic_target = base + fn_off;
                break;
            }
        }
    }

    // Scan 3: RigidBody::SetKinematicTarget sits right after nn::bezel::RigidBody::GetShape() const
    // and issues ldr x8, [x8, #0x1b8] + blr x8.
    const uint64_t get_shape = find_symbol("_ZNK2nn5bezel9RigidBody8GetShapeEv");
    if (get_shape >= base + mi->text && get_shape < base + text_end) {
        const uint64_t start_off = get_shape - base;
        const uint64_t scan_end = std::min(text_end, start_off + 0x200);
        for (uint64_t off = start_off; off + 8 <= scan_end; off += 4) {
            if (ld<uint32_t>(base + off) == 0xF940DD08u && ld<uint32_t>(base + off + 4) == 0xD63F0100u) {
                g_mps_rb_set_kinematic_lr = base + off + 8;
                break;
            }
        }
    }

    log("mps: PhysX setKinematicTarget guard: scb=%llx, target=%llx, rb_lr=%llx",
        (unsigned long long)scb_set_kt,
        (unsigned long long)g_mps_px_set_kinematic_target,
        (unsigned long long)g_mps_rb_set_kinematic_lr);
}

Fn g_mps_ar_pop = nullptr;
Fn g_mps_ar_prep = nullptr;
Fn g_mps_ar_open = nullptr;
Fn g_mps_ar_ready = nullptr;
Fn g_mps_ar_finish = nullptr;

void mps_async_reader_wrapper(CPU& c) {
    nx::mps_guards::run_async_reader_wrapper(
        c,
        [](uint64_t a) { return ld_acq<uint8_t>(a); },
        [](uint64_t a) { return ld_acq<uint32_t>(a); },
        [](uint64_t a) { return ld<uint64_t>(a); },
        []() { plat::yield(); },
        g_mps_ar_pop, g_mps_ar_prep, g_mps_ar_open, g_mps_ar_ready, g_mps_ar_finish);
}

void init_mps_async_reader_guard() {
    if (!game::kInfo.id || std::strcmp(game::kInfo.id, "mps") != 0) return;

    const LoadedModule* main_lm = nullptr;
    for (const LoadedModule& lm : g_modules) {
        if (lm.info && lm.info->name && std::strcmp(lm.info->name, "main") == 0) {
            main_lm = &lm;
            break;
        }
    }
    if (!main_lm || !main_lm->info || !main_lm->table) return;

    const ModuleInfo* mi = main_lm->info;
    const uint64_t base = main_lm->base;
    const uint64_t text_start = mi->text;
    const uint64_t text_end = mi->text + mi->text_size;

    const mps_guards::AsyncReaderMatch m = mps_guards::scan_async_reader(
        text_start, text_end,
        [base](uint64_t off) { return ld<uint32_t>(base + off); },
        [main_lm, text_start, text_end](uint64_t off) {
            return off >= text_start && off < text_end && (off & 3) == 0 && main_lm->table[off >> 2] != nullptr;
        });

    if (!m.found) {
        log("mps: async reader TOCTOU guard: pattern not found");
        return;
    }

    g_mps_ar_pop = main_lm->table[m.pop_off >> 2];
    g_mps_ar_prep = main_lm->table[m.prep_off >> 2];
    g_mps_ar_open = main_lm->table[m.open_off >> 2];
    g_mps_ar_ready = main_lm->table[m.ready_off >> 2];
    g_mps_ar_finish = main_lm->table[m.finish_off >> 2];
    if (!g_mps_ar_pop || !g_mps_ar_prep || !g_mps_ar_open || !g_mps_ar_ready || !g_mps_ar_finish ||
        !main_lm->table[m.fn_off >> 2]) {
        log("mps: async reader TOCTOU guard: missing function entry for matched offsets (fn=%llx)",
            (unsigned long long)m.fn_off);
        return;
    }

    main_lm->table[m.fn_off >> 2] = mps_async_reader_wrapper;
    log("mps: async reader TOCTOU guard installed at main+%llx (pop=%llx prep=%llx open=%llx ready=%llx finish=%llx)",
        (unsigned long long)m.fn_off,
        (unsigned long long)m.pop_off,
        (unsigned long long)m.prep_off,
        (unsigned long long)m.open_off,
        (unsigned long long)m.ready_off,
        (unsigned long long)m.finish_off);
}

void init_mps_model_guards() {
    if (!game::kInfo.id || std::strcmp(game::kInfo.id, "mps") != 0) return;
    g_mps_get_bone_translation = find_symbol("_ZN3bex5Model18GetBoneTranslationEPKc");
    log("mps: bex::Model::GetBoneTranslation guard: target=%llx",
        (unsigned long long)g_mps_get_bone_translation);
}

void init_mps_connect_internet_guard() {
    if (!game::kInfo.id || std::strcmp(game::kInfo.id, "mps") != 0) return;
    const uint64_t ctor = find_symbol("_ZN2hs20ConnectInternetFiberC1Ea");
    if (!ctor) return;
    const LoadedModule* main_lm = nullptr;
    for (const LoadedModule& lm : g_modules) {
        if (lm.info && lm.info->name && std::strcmp(lm.info->name, "main") == 0) {
            main_lm = &lm;
            break;
        }
    }
    if (!main_lm || !main_lm->info || ctor < main_lm->base) return;
    const uint64_t base = main_lm->base;
    const uint64_t text_start = main_lm->info->text;
    const uint64_t text_end = main_lm->info->text + main_lm->info->text_size;
    const auto m = nx::mps_guards::scan_connect_internet_fiber(
        base, ctor - base, text_start, text_end,
        [base](uint64_t off) { return ld<uint32_t>(base + off); },
        [](uint64_t addr) { return ld<uint64_t>(addr); });
    if (!m.found) {
        log("mps: hs::ConnectInternetFiber guard: pattern not found (ctor=%llx)",
            (unsigned long long)(ctor - base));
        return;
    }
    g_mps_connect_internet_run = base + m.run_off;
    g_mps_connect_internet_yield = base + m.yield_off;
    log("mps: hs::ConnectInternetFiber guard: run=main+%llx yield=main+%llx",
        (unsigned long long)m.run_off, (unsigned long long)m.yield_off);
}

}  // namespace

// ---- logging --------------------------------------------------------------------------------------------------

void init_log_file_once() {
    std::call_once(g_log_init_once, [] {
        const char* path = std::getenv("NX_LOG");
#if defined(__ANDROID__)
        std::string def = plat::data_root() + "/nx.log";  // next to the data, readable from the phone
#elif defined(_WIN32)
        std::string def = plat::data_root() + "/nx.log";  // direct Explorer launch uses the same log location as the old batch launcher
#else
        // A developer's private/<game> keeps it at private/nx.log, where the test tools read it; a release's data
        // folder ($XDG_DATA_HOME/superwonders, a portable data/) keeps it inside, with everything else of the player's.
        const std::string root = plat::data_root();
        std::string def = root == game::kInfo.pc_data_root ? root + "/../nx.log" : root + "/nx.log";
#endif
        std::string file = path ? path : def;
        // Keep the previous session's log (a problem report should survive reopening the game or updater).
        const std::filesystem::path lock_p = plat::u8path(plat::data_root()) / "session.lock";
        const std::filesystem::path log_p = plat::u8path(file);
        const std::filesystem::path prev_p = plat::u8path(file + ".prev");
        std::error_code ec;
        const auto prev_sz = std::filesystem::file_size(prev_p, ec);
        const bool has_rich_prev = !ec && prev_sz > 1024;
        ec.clear();
        const auto log_sz = std::filesystem::file_size(log_p, ec);
        const bool short_or_missing_log = ec || log_sz < 1024;
        ec.clear();
        const bool keep_prev = std::filesystem::exists(lock_p, ec) && has_rich_prev && short_or_missing_log;
        if (!keep_prev) {
            std::filesystem::remove(prev_p, ec);
            ec.clear();
            std::filesystem::rename(log_p, prev_p, ec);
        }
        g_log_file = plat::fopen_utf8(file, "w");
        // Immortal heap allocation so detached background threads calling nx::log() during exit cannot hit static-destruction UAF.
        g_async_log = new AsyncLogger(
            [](const std::string& line) {
                plat::log_line(line.c_str());
                if (g_log_file) {
                    std::fwrite(line.data(), 1, line.size(), g_log_file);
                    std::fputc('\n', g_log_file);
                }
            },
            [] {
                if (g_log_file) std::fflush(g_log_file);
            },
            [] {
                plat::set_thread_name("nx log");
                plat::set_thread_low_priority();
            });
        if (const char* e = std::getenv("NX_LOG_SYNC"); e && e[0] != '0') g_async_log->set_sync_mode(true);
        std::atexit([] { nx::flush_log(1000); });
    });
}

void log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    init_log_file_once();
    ft::add(ft::kLogLines);  // the frame trace's log position (frametrace.h)
    g_async_log->push(std::string(buf));
}

void flush_log(uint32_t timeout_ms) {
    if (g_async_log) g_async_log->flush(timeout_ms);
}

void log_begin_crash() {
    if (g_async_log) g_async_log->enter_crash_mode();
}

void fatal(const char* fmt, ...) {
    log_begin_crash();
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log("FATAL: %s", buf);
    flush_log(1000);
    crash_recovery::record_fatal(buf);
    crash_recovery::spawn_crash_dialog_now();
    plat::exit_process(1);
}

// ---- HLE registry ---------------------------------------------------------------------------------------------

HleRegistrar::HleRegistrar(const char* name, HleFn fn) { registry()[name] = fn; }

HleFn hle_lookup(const char* name) {
    auto it = registry().find(name);
    return it == registry().end() ? nullptr : it->second;
}

static void missing_stub(CPU& c) {
    // Name comes from the thunk that dispatched here.
    log("missing import called: %s (lr %s) -> 0", t_missing_name, describe(c.x[30]).c_str());
    c.x[0] = 0;
}

uint64_t hle_address_or(const char* name, HleFn fallback) {
    static std::mutex lock;  // NVN hands out procs by name at run time, from any thread
    std::lock_guard lk(lock);
    // Other threads index g_thunks while we add to it: never reallocate (one entry per 16 bytes of the region).
    if (g_thunks.capacity() < kThunkSize / 16) g_thunks.reserve(kThunkSize / 16);
    auto it = g_thunk_by_name.find(name);
    if (it != g_thunk_by_name.end()) return it->second;
    if (g_thunks.size() == kThunkSize / 16) fatal("out of HLE thunks");
    HleFn fn = hle_lookup(name);
    uint64_t addr = kThunkBase + g_thunks.size() * 16;
    g_thunks.push_back({name, fn ? fn : fallback});
    g_thunk_by_name[name] = addr;
    return addr;
}

uint64_t hle_address(const char* name) { return hle_address_or(name, missing_stub); }

const char* hle_current_name() { return t_missing_name; }

// ---- dispatch -------------------------------------------------------------------------------------------------

// Indirect calls (every blr of the game) and module_at() look modules up here via immutable slots published atomically.
struct FastSlot {
    LoadedModule lm;
    uint64_t text_size;
};
constexpr size_t kMaxFastModules = 64;
std::atomic<const FastSlot*> g_fast[kMaxFastModules]{};
std::atomic<size_t> g_fast_count{0};
std::mutex g_mod_lock;

const LoadedModule* module_at(uint64_t addr) {
    const size_t n = g_fast_count.load(std::memory_order_acquire);
    for (size_t k = 0; k < n; k++) {
        const FastSlot* s = g_fast[k].load(std::memory_order_acquire);
        if (s && addr - s->lm.base < s->lm.size) return &s->lm;
    }
    return nullptr;
}

std::string describe(uint64_t addr) {
    char buf[512];
    if (addr - kThunkBase < kThunkSize) {
        size_t i = (addr - kThunkBase) / 16;
        snprintf(buf, sizeof buf, "hle:%s", i < g_thunks.size() ? g_thunks[i].name.c_str() : "?");
        return buf;
    }
    const LoadedModule* m = module_at(addr);
    if (!m) {
        snprintf(buf, sizeof buf, "%llx", (unsigned long long)addr);
        return buf;
    }
    uint64_t off = addr - m->base;
    // Nearest preceding function symbol.
    const Symbol* best = nullptr;
    for (size_t k = 0; k < m->info->symbol_count; k++) {
        const Symbol& s = m->info->symbols[k];
        if (s.imported || s.type != 2 || s.value > off) continue;
        if (!best || s.value > best->value) best = &s;
    }
    return diag::format_symbol_offset(m->info->name, off, best ? best->name : nullptr, best ? best->value : 0,
                                      best ? best->size : 0);
}

void backtrace(CPU& c);

void call(CPU& c, uint64_t t) {
    // Wonder's per-frame routine and frame governor have a few useful indirect-call sites. When requested,
    // report distinct targets and batch timing/value data without flooding nx.log.
    static const bool trace_frame_callbacks = [] {
        const char* e = std::getenv("NX_TRACE_FRAME_CALLBACKS");
        return e && *e && *e != '0';
    }();
    int frame_callback_site = -1;
    if (trace_frame_callbacks) {
        constexpr uint64_t main_base = 0x4000000000ull;
        constexpr std::array<uint64_t, 6> call_sites = {0xe18d4, 0xe18e4, 0xe18f4, 0xe1914, 0xe1928, 0xe16ac};
        constexpr std::array<const char*, 6> slots = {"vtable+0xe8", "vtable+0xf0", "vtable+0x70",
                                                      "vtable+0x110", "vtable+0x118", "governor-value"};
        const uint64_t lr = c.x[30];
        if (lr >= main_base) {
            const uint64_t off = lr - main_base;
            for (size_t site = 0; site < call_sites.size(); ++site) {
                if (off != call_sites[site]) continue;
                frame_callback_site = static_cast<int>(site);
                static std::mutex trace_lock;
                static std::array<std::array<uint64_t, 4>, 6> seen_targets{};
                static std::array<size_t, 6> seen_counts{};
                bool first = false;
                {
                    std::lock_guard lk(trace_lock);
                    auto& targets = seen_targets[site];
                    size_t& count = seen_counts[site];
                    first = std::find(targets.begin(), targets.begin() + count, t) == targets.begin() + count;
                    if (first && count < targets.size()) targets[count++] = t;
                    else first = false;
                }
                if (first)
                    log("frame-callback: main+%llx %s -> %s (target %llx, x0 %llx, x1 %llx)",
                        (unsigned long long)off, slots[site], describe(t).c_str(), (unsigned long long)t,
                        (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
                break;
            }
            // These are the indirect child calls inside the two most expensive per-frame callbacks
            // identified so far. Mapping their targets will show which subsystem actually receives
            // the update and where the elapsed-time value is consumed.
            constexpr std::array<uint64_t, 29> child_call_sites = {
                0xf20c0, 0xf20d4, 0xf20e4, 0xf2100, 0xf2118, 0xf2130, 0xf2148, 0xf2164, 0xf2194,
                0xf21d8, 0xf21e4, 0xf21f8, 0xf2210, 0xf224c, 0xf22b4, 0xf22c8, 0xf22dc, 0xf22f0,
                0xf2398, 0xf70e0, 0xf7114, 0xf7128, 0xf7144, 0xf7170, 0xf7198, 0xf71e4, 0xf7208,
                0xf7224, 0xf7374};
            for (size_t site = 0; site < child_call_sites.size(); ++site) {
                if (off != child_call_sites[site]) continue;
                static std::mutex child_trace_lock;
                static std::array<std::array<uint64_t, 4>, child_call_sites.size()> child_targets{};
                static std::array<size_t, child_call_sites.size()> child_counts{};
                bool first = false;
                {
                    std::lock_guard lk(child_trace_lock);
                    auto& targets = child_targets[site];
                    size_t& count = child_counts[site];
                    first = std::find(targets.begin(), targets.begin() + count, t) == targets.begin() + count;
                    if (first && count < targets.size()) targets[count++] = t;
                    else first = false;
                }
                if (first)
                    log("frame-child: main+%llx -> %s (target %llx, x0 %llx, x1 %llx)",
                        (unsigned long long)off, describe(t).c_str(), (unsigned long long)t,
                        (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
                break;
            }
        }
    }
    if (g_uw_cull_active) [[unlikely]] {
        for (size_t i = 0; i < g_uw_cull_wrapper_count; ++i) {
            if (t == g_uw_cull_wrappers[i]) {
                const uint64_t a = c.x[0] ? ld<uint64_t>(c.x[0] + 8) : 0;
                const uint64_t vol = a ? ld<uint64_t>(a + 0x20) : 0;
                if (vol) nvn::uw_register_mps_view_volume(vol);
                static std::atomic<bool> logged_wrap{false};
                if (!logged_wrap.exchange(true, std::memory_order_relaxed))
                    log("nvn: ultrawide: frustum wrapper triggered at %llx (vol %llx -> 4 planes)",
                        (unsigned long long)t, (unsigned long long)vol);
                break;
            }
        }
        if (g_uw_cull_job && t == g_uw_cull_job) {
            const uint64_t a0 = c.x[1] ? ld<uint64_t>(c.x[1]) : 0;
            const uint64_t ctx = a0 ? ld<uint64_t>(a0 + 0x28) : 0;
            const uint64_t vol = ctx ? ld<uint64_t>(ctx) : 0;
            if (is_guest_vol(vol) && ld<int32_t>(vol + 0xe0) == 6) {
                nvn::uw_register_mps_view_volume(vol);
                static std::atomic<bool> logged_job{false};
                if (!logged_job.exchange(true, std::memory_order_relaxed))
                    log("nvn: ultrawide: frustum job relaxed ViewVolume %llx", (unsigned long long)vol);
            }
        } else if (g_uw_cull_effect_lr && c.x[30] == g_uw_cull_effect_lr) {
            const uint64_t vol = c.x[19];
            if (is_guest_vol(vol) && ld<int32_t>(vol + 0xe0) == 6) {
                nvn::uw_register_mps_view_volume(vol);
                static std::atomic<bool> logged_fx{false};
                if (!logged_fx.exchange(true, std::memory_order_relaxed))
                    log("nvn: ultrawide: frustum effect relaxed ViewVolume %llx", (unsigned long long)vol);
            }
        }
    }
    if ((g_mps_px_set_kinematic_target && t == g_mps_px_set_kinematic_target) ||
        (g_mps_rb_set_kinematic_lr && c.x[30] == g_mps_rb_set_kinematic_lr)) [[unlikely]] {
        const uint64_t actor = c.x[0];
        if (actor && ld<uint64_t>(actor + 0x60) == 0) {
            static std::atomic<uint32_t> logged_null_scene{0};
            const uint32_t n = logged_null_scene.fetch_add(1, std::memory_order_relaxed);
            if (n < 5) {
                const uint32_t scb_state = ld<uint32_t>(actor + 0x68);
                log("mps: PhysX setKinematicTarget on actor %llx with null scene (state=%08x, target=%s, lr=%s) -> fallback to setGlobalPose",
                    (unsigned long long)actor, scb_state, describe(t).c_str(), describe(c.x[30]).c_str());
            }
            const uint64_t vtable = ld<uint64_t>(actor);
            const uint64_t set_global_pose = vtable ? ld<uint64_t>(vtable + 0xb0) : 0;
            if (set_global_pose) {
                c.x[2] = 1;  // autowake = true (matches RigidBody::SetKinematicTarget's !mEnabled path)
                t = set_global_pose;
            } else {
                return;
            }
        }
    }
    static std::atomic<uint32_t> logged_null_model{0};
    if (nx::mps_guards::guard_null_get_bone_translation(
            c, t, g_mps_get_bone_translation, logged_null_model,
            [](uint64_t lr) {
                log("mps: bex::Model::GetBoneTranslation(NULL) guarded (lr=%s) -> returning far sentinel",
                    describe(lr).c_str());
            })) [[unlikely]] {
        return;
    }
    if (g_mps_connect_internet_run && t == g_mps_connect_internet_run) [[unlikely]] {
        nx::mps_guards::run_connect_internet_guard(
            c, g_mps_connect_internet_yield,
            [](uint64_t addr) { return ld<uint32_t>(addr); },
            [](uint64_t addr, uint8_t v) { st<uint8_t>(addr, v); },
            [](uint64_t addr, uint32_t v) { st<uint32_t>(addr, v); },
            [](CPU& cpu, uint64_t target) { call(cpu, target); },
            [] {
                log("mps: blocked Nintendo Switch Online internet connection attempt (use Online Play in Party Plaza)");
                const bool pt = (overlay::menu_language() == 13);
                overlay::notify(pt ? "O online oficial da Nintendo não está disponível. Use Online Play no Party Plaza (Relay Server)."
                                   : "Nintendo Switch Online isn't available. Use Online Play in Party Plaza (Relay Server).");
            });
        return;
    }
    const size_t fast_n = g_fast_count.load(std::memory_order_acquire);
    for (size_t k = 0; k < fast_n; k++) {
        const FastSlot* s = g_fast[k].load(std::memory_order_acquire);
        if (!s) continue;
        uint64_t off = t - s->lm.base;
        if (off < s->text_size) [[likely]] {
            Fn fn = s->lm.table[off >> 2];
            if (!fn) [[unlikely]] {
                for (int k = 0; k < 31; k += 4)
                    log("  x%-2d %016llx %016llx %016llx %016llx", k, (unsigned long long)c.x[k],
                        (unsigned long long)c.x[k + 1], (unsigned long long)c.x[k + 2],
                        (unsigned long long)(k + 3 < 31 ? c.x[k + 3] : c.x[31]));
                backtrace(c);
                fatal("call into the middle of a function: %s (lr %s)", describe(t).c_str(), describe(c.x[30]).c_str());
            }
            if (trace_frame_callbacks && frame_callback_site >= 0) {
                using Clock = std::chrono::steady_clock;
                const auto start = Clock::now();
                // main+0xe1914 stores the elapsed guest ticks at object+0x118 immediately
                // before dispatching this callback. Capture that delta and the callback's
                // host cost in batches so the trace can tell whether the game update is
                // tied to elapsed time without producing a log line every frame.
                uint64_t guest_delta_ticks = 0;
                if (frame_callback_site == 3 && c.x[0])
                    guest_delta_ticks = ld<uint64_t>(c.x[0] + 0x118);
                const uint64_t governor_value = frame_callback_site == 5 ? c.x[1] : 0;
                fn(c);
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
                struct FrameCallbackStats {
                    uint64_t count = 0;
                    uint64_t guest_ticks = 0;
                    uint64_t min_ticks = UINT64_MAX;
                    uint64_t max_ticks = 0;
                    uint64_t host_ns = 0;
                    uint64_t max_host_ns = 0;
                    uint64_t value_one = 0;
                    uint64_t value_two = 0;
                    uint64_t value_other = 0;
                    uint64_t min_value = UINT64_MAX;
                    uint64_t max_value = 0;
                };
                static std::mutex stats_lock;
                static std::array<FrameCallbackStats, 6> stats{};
                bool report = false;
                FrameCallbackStats snapshot;
                {
                    std::lock_guard lk(stats_lock);
                    auto& s = stats[frame_callback_site];
                    ++s.count;
                    if (frame_callback_site == 3) {
                        s.guest_ticks += guest_delta_ticks;
                        s.min_ticks = std::min(s.min_ticks, guest_delta_ticks);
                        s.max_ticks = std::max(s.max_ticks, guest_delta_ticks);
                    }
                    if (frame_callback_site == 5) {
                        s.min_value = std::min(s.min_value, governor_value);
                        s.max_value = std::max(s.max_value, governor_value);
                        if (governor_value == 1) ++s.value_one;
                        else if (governor_value == 2) ++s.value_two;
                        else ++s.value_other;
                    }
                    const auto host_ns = static_cast<uint64_t>(elapsed);
                    s.host_ns += host_ns;
                    s.max_host_ns = std::max(s.max_host_ns, host_ns);
                    if (s.count >= 300) {
                        snapshot = s;
                        s = {};
                        report = true;
                    }
                }
                if (report) {
                    constexpr std::array<const char*, 6> names = {"vtable+0xe8", "vtable+0xf0", "vtable+0x70",
                                                                   "vtable+0x110", "vtable+0x118", "governor-value"};
                    if (frame_callback_site == 3) {
                        log("frame-callback-stats: %s n=%llu guest-delta-us min/avg/max=%.2f/%.2f/%.2f host-us avg/max=%.2f/%.2f",
                            names[frame_callback_site], (unsigned long long)snapshot.count,
                            double(snapshot.min_ticks) * 1'000'000.0 / 19'200'000.0,
                            double(snapshot.guest_ticks) * 1'000'000.0 / (19'200'000.0 * snapshot.count),
                            double(snapshot.max_ticks) * 1'000'000.0 / 19'200'000.0,
                            double(snapshot.host_ns) / (1000.0 * snapshot.count),
                            double(snapshot.max_host_ns) / 1000.0);
                    } else if (frame_callback_site == 5) {
                        log("frame-callback-stats: %s n=%llu value[min/max]=%llu/%llu counts[1/2/other]=%llu/%llu/%llu host-us avg/max=%.2f/%.2f",
                            names[frame_callback_site], (unsigned long long)snapshot.count,
                            (unsigned long long)snapshot.min_value, (unsigned long long)snapshot.max_value,
                            (unsigned long long)snapshot.value_one, (unsigned long long)snapshot.value_two,
                            (unsigned long long)snapshot.value_other,
                            double(snapshot.host_ns) / (1000.0 * snapshot.count),
                            double(snapshot.max_host_ns) / 1000.0);
                    } else {
                        log("frame-callback-stats: %s n=%llu host-us avg/max=%.2f/%.2f", names[frame_callback_site],
                            (unsigned long long)snapshot.count, double(snapshot.host_ns) / (1000.0 * snapshot.count),
                            double(snapshot.max_host_ns) / 1000.0);
                    }
                }
            } else {
                fn(c);
            }
            return;
        }
    }
    uint64_t off = t - kThunkBase;
    if (off < kThunkSize && off / 16 < g_thunks.size()) {
        const Thunk& th = g_thunks[off / 16];
        if (g_trace) log("hle %s", th.name.c_str());
        const char* prev = t_missing_name;
        t_missing_name = th.name.c_str();
        th.fn(c);
        t_missing_name = prev;
        return;
    }
    for (uint64_t fp = c.x[29], k = 0; k < 16 && fp && (fp & 7) == 0 && fp >= kModuleBase; ++k) {
        const uint64_t lr = ld<uint64_t>(fp + 8);
        if (!lr) break;
        log("  #%llu  %s  (fp %llx)", (unsigned long long)k, describe(lr).c_str(), (unsigned long long)fp);
        const uint64_t next = ld<uint64_t>(fp);
        if (next <= fp) break;
        fp = next;
    }
    fatal("call to %llx (%s), lr %s", (unsigned long long)t, describe(t).c_str(), describe(c.x[30]).c_str());
}

void trace_sp(CPU& c, uint64_t pc) {
    if (pc == NX_BASE + 0x160deb0ull) {
        log("widescreen aspect: value %.7g target %llx caller %s",
            double(c.v[0].f32[0]), (unsigned long long)c.x[8], describe(c.x[30]).c_str());
        return;
    }
    log("sp %llx x19 %llx at %s", (unsigned long long)c.x[31], (unsigned long long)c.x[19], describe(pc).c_str());
}

[[noreturn]] void unimpl(CPU& c, uint64_t pc, const char* what) {
    for (int k = 0; k < 31; k += 4)
        log("  x%-2d %016llx %016llx %016llx %016llx", k, (unsigned long long)c.x[k], (unsigned long long)c.x[k + 1],
            (unsigned long long)c.x[k + 2], (unsigned long long)(k + 3 < 32 ? c.x[k + 3] : 0));
    backtrace(c);
    fatal("unimplemented instruction at %s: %s (lr %s)", describe(pc).c_str(), what, describe(c.x[30]).c_str());
}

// ---- loading and linking --------------------------------------------------------------------------------------

uint64_t find_symbol(const char* name) {
    auto it = g_exports.find(name);
    return it == g_exports.end() ? 0 : it->second;
}

void load_modules(const ModuleInfo* const* mods, size_t count, const std::string& data_dir) {
    g_modules.reserve(kMaxFastModules);
    // Map every module first so symbols of all of them are known before relocating.
    for (size_t i = 0; i < count; i++) {
        const ModuleInfo* mi = mods[i];
        uint64_t image = mi->data + mi->data_size;
        uint64_t size = ((mi->bss + mi->bss_size) + 0xFFF) & ~0xFFFull;
        if (!commit(mi->base, size)) fatal("cannot commit module %s", mi->name);
        std::string path = data_dir + "/" + mi->name + ".bin";
        std::ifstream f(plat::u8path(path), std::ios::binary);
        if (!f) fatal("missing %s (run tools/nso2bin.py)", path.c_str());
        f.read(reinterpret_cast<char*>(mi->base), std::streamsize(image));
        if (uint64_t(f.gcount()) != image) fatal("%s: expected %llx bytes", path.c_str(), (unsigned long long)image);
        // Diagnostic comparison with StevensND / KeatonTheBot's Wonder 32:9 patch.
        const char* mod_probe = std::getenv("NX_TERRAIN_MOD_ASPECT_TEST");
        if (mod_probe && std::strcmp(mod_probe, "1") == 0 && std::strcmp(mi->name, "main") == 0 &&
            game::kInfo.program_id == 0x010015100B514000ull) {
            constexpr uint64_t kAspectOffsets[] = {0x29b5fe8, 0x2aeedb4};  // 1.0.0, 1.2.1
            bool patched = false;
            for (uint64_t off : kAspectOffsets) {
                if (off < 4 || off + 8 > image) continue;
                uint32_t* word = reinterpret_cast<uint32_t*>(mi->base + off);
                if (word[0] == 0x3fe38e3bu && word[-1] == 0xc7c34f80u && word[1] == 0x429c774cu) {
                    float aspect = 32.0f / 9.0f;
                    const char* requested = std::getenv("NX_ULTRAWIDE");
                    unsigned width = 0, height = 0;
                    if (requested && ((std::sscanf(requested, "%ux%u", &width, &height) == 2) ||
                                      (std::sscanf(requested, "%u:%u", &width, &height) == 2)) &&
                        width && height && float(width) / float(height) >= 16.0f / 9.0f &&
                        float(width) / float(height) <= 16.0f / 3.0f)
                        aspect = float(width) / float(height);
                    std::memcpy(word, &aspect, sizeof aspect);
                    log("terrain mod aspect test: main+%llx 16:9 -> %.5f before constructors",
                        (unsigned long long)off, double(aspect));
                    patched = true;
                    break;
                }
            }
            if (!patched) log("terrain mod aspect test: incompatible game version; unchanged");
        }
        vm_set(mi->base + mi->text, mi->text_size, kMemCode, 5);
        vm_set(mi->base + mi->ro, mi->ro_size, kMemCode, 1);
        vm_set(mi->base + mi->data, size - mi->data, kMemCodeData, 3);

        LoadedModule lm{mi, mi->base, size, new Fn[mi->text_size / 4]()};
        for (size_t k = 0; k < mi->func_count; k++) lm.table[mi->funcs[k].offset / 4] = mi->funcs[k].fn;
        g_modules.push_back(lm);
        size_t idx = g_fast_count.load(std::memory_order_relaxed);
        if (idx < kMaxFastModules) {
            auto* slot = new FastSlot{lm, mi->text_size};
            g_fast[idx].store(slot, std::memory_order_release);
            g_fast_count.store(idx + 1, std::memory_order_release);
        }

        for (size_t k = 0; k < mi->symbol_count; k++) {
            const Symbol& s = mi->symbols[k];
            if (s.imported || !s.name[0] || s.bind == 0) continue;  // skip locals
            auto it = g_exports.find(s.name);
            if (it == g_exports.end() || s.bind == 1)  // global beats weak; first global wins
                if (it == g_exports.end()) g_exports[s.name] = mi->base + s.value;
        }
        log("loaded %s at %llx (%llu functions, %llu relocs)", mi->name, (unsigned long long)mi->base,
            (unsigned long long)mi->func_count, (unsigned long long)mi->reloc_count);
    }

    size_t hle = 0, missing = 0, linked = 0;
    for (auto& lm : g_modules) {
        const ModuleInfo* mi = lm.info;
        for (size_t k = 0; k < mi->reloc_count; k++) {
            const Reloc& r = mi->relocs[k];
            uint64_t* slot = reinterpret_cast<uint64_t*>(lm.base + r.offset);
            if (r.type == R_AARCH64_RELATIVE) {
                *slot = lm.base + uint64_t(r.addend);
                continue;
            }
            if (r.type != R_AARCH64_GLOB_DAT && r.type != R_AARCH64_JUMP_SLOT && r.type != R_AARCH64_ABS64) {
                log("%s: relocation type %u at %llx not handled", mi->name, r.type, (unsigned long long)r.offset);
                continue;
            }
            const Symbol& s = mi->symbols[r.sym];
            uint64_t target = 0;
            if (s.type == 2 || s.imported) {
                if (hle_lookup(s.name)) {
                    target = hle_address(s.name);
                    hle++;
                }
            }
            if (!target) {
                target = find_symbol(s.name);
                if (target) linked++;
            }
            if (!target && !s.imported) target = lm.base + s.value;
            if (!target) {
                // Unresolved: functions get a logging stub; data stays null.
                if (s.type == 2 || s.type == 0) target = hle_address(s.name);
                missing++;
            }
            *slot = target + uint64_t(r.addend);
        }
    }
    log("linked: %zu to HLE, %zu across modules, %zu unresolved", hle, linked, missing);
    init_mps_uw_culling();
    init_mps_physx_guards();
    init_mps_async_reader_guard();
    init_mps_model_guards();
    init_mps_connect_internet_guard();
    init_mps_achievement_hooks();
}

void poll_mps_achievements() {
    if (!g_mps_ach_ready) return;
    if (!is_guest_ptr(g_mps_game_work_got) || !is_guest_ptr(g_mps_save_data_mgr_got)) return;
    const uint64_t gw_slot = ld<uint64_t>(g_mps_game_work_got);
    const uint64_t sdm_slot = ld<uint64_t>(g_mps_save_data_mgr_got);
    if (!is_guest_ptr(gw_slot) || !is_guest_ptr(sdm_slot)) return;
    const uint64_t gw = ld<uint64_t>(gw_slot);
    const uint64_t sdm = ld<uint64_t>(sdm_slot);
    if (!is_guest_heap(gw, g_mps_ach_offset + 8) || !is_guest_heap(sdm, 16)) return;
    const uint64_t sd = ld<uint64_t>(sdm + 8);
    if (!is_guest_heap(sd, g_mps_bgm_offset + 1)) return;

    const uint64_t ach = ld<uint64_t>(gw + g_mps_ach_offset);
    const uint8_t bgm = ld<uint8_t>(sd + g_mps_bgm_offset) & 0x1Fu;

    if (!g_mps_ach_baseline) {
        // Wait for the initial save-load window to settle so we don't snapshot zeros before LoadUserParam runs.
        if (ach != 0 || bgm != 0 || !achievements::in_save_load_window()) {
            g_mps_ach_baseline = true;
            g_mps_last_sd = sd;
            g_mps_last_ach = ach;
            g_mps_last_bgm = bgm;
            achievements::on_save_loaded(ach, bgm);
        }
        return;
    }

    if (sd != g_mps_last_sd) {
        g_mps_last_sd = sd;
        g_mps_last_ach = ach;
        g_mps_last_bgm = bgm;
        achievements::on_save_loaded(ach, bgm);
        return;
    }

    if (ach == g_mps_last_ach && bgm == g_mps_last_bgm) return;

    const uint64_t ach_added = ach & ~g_mps_last_ach;
    const uint8_t bgm_added = uint8_t(bgm & ~g_mps_last_bgm);
    int ach_bits = 0;
    for (uint64_t x = ach_added; x; x &= (x - 1)) ++ach_bits;

    g_mps_last_ach = ach;
    g_mps_last_bgm = bgm;

    // A sudden burst of unlocks (or any change during a save-load window) is treated as already-earned save data.
    if (achievements::in_save_load_window() || ach_bits >= 3) {
        achievements::on_save_loaded(ach, bgm);
        return;
    }
    if (ach_added) achievements::on_live_achieve_mask(ach);
    if (bgm_added) achievements::on_live_boards_mask(bgm);
}

namespace {

constexpr uint64_t kNroRegionBase = kModuleBase + 0x08000000ull;  // 0x40_0800_0000 .. 0x40_2000_0000 (384 MiB)
constexpr uint64_t kNroSlotStride = 0x01000000ull;                // 16 MiB per dynamic NRO slot
constexpr size_t kNroMaxSlots = 24;
bool g_nro_slot_used[kNroMaxSlots] = {};

struct DynamicNroRecord {
    size_t slot = 0;
    size_t fast_idx = 0;
    const FastSlot* fast_slot = nullptr;
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t* base_ptr = nullptr;
    const ModuleInfo* info = nullptr;
    Fn* table = nullptr;
    uint64_t dt_init = 0;
    uint64_t dt_fini = 0;
    std::vector<std::string> exported_names;
};
struct DeadFastEntry {
    const FastSlot* slot = nullptr;
    Fn* table = nullptr;
};
constexpr size_t kDeadFastGrace = 8;
std::vector<DeadFastEntry> g_dead_fast;
std::vector<DynamicNroRecord> g_dynamic_nros;
constexpr size_t kMaxRetiredNros = 8;
size_t g_next_nro_slot = 0;
std::vector<DynamicNroRecord> g_retired_nros;

void reclaim_retired_nro_locked(DynamicNroRecord& rec) {
    g_fast[rec.fast_idx].store(nullptr, std::memory_order_release);
    for (auto mit = g_modules.begin(); mit != g_modules.end(); ++mit) {
        if (mit->base == rec.base) {
            g_modules.erase(mit);
            break;
        }
    }
    if (rec.base_ptr && *rec.base_ptr == rec.base) *rec.base_ptr = 0;
    g_dead_fast.push_back({rec.fast_slot, rec.table});
    while (g_dead_fast.size() > kDeadFastGrace) {
        DeadFastEntry old = g_dead_fast.front();
        g_dead_fast.erase(g_dead_fast.begin());
        delete old.slot;
        delete[] old.table;
    }
    vm_set(rec.base, rec.size, kMemFree, 0);
    decommit(rec.base, rec.size);
    g_nro_slot_used[rec.slot] = false;
}

void parse_nro_dynamic_init_fini(uint64_t base, uint64_t total_size, uint64_t& dt_init, uint64_t& dt_fini) {
    dt_init = 0;
    dt_fini = 0;
    if (total_size < 0x10) return;
    uint32_t mod_off = ld<uint32_t>(base + 4);
    if (mod_off == 0 || uint64_t(mod_off) + 16 > total_size) return;
    if (std::memcmp(reinterpret_cast<const void*>(base + mod_off), "MOD0", 4) != 0) return;
    int32_t dyn_rel = ld<int32_t>(base + mod_off + 4);
    int64_t dyn_off = int64_t(mod_off) + int64_t(dyn_rel);
    if (dyn_off < 0 || uint64_t(dyn_off) + 16 > total_size) return;
    for (uint64_t pos = uint64_t(dyn_off); pos + 16 <= total_size; pos += 16) {
        int64_t tag = ld<int64_t>(base + pos);
        uint64_t val = ld<uint64_t>(base + pos + 8);
        if (tag == 0) break;
        if (tag == 12) dt_init = val;  // DT_INIT
        if (tag == 13) dt_fini = val;  // DT_FINI
    }
}

void call_preserving_regs(CPU& c, uint64_t target) {
    uint64_t saved[13];
    for (int r = 19; r <= 31; r++) saved[r - 19] = c.x[r];
    call(c, target);
    for (int r = 19; r <= 31; r++) c.x[r] = saved[r - 19];
}

}  // namespace

uint64_t load_dynamic_module(CPU& c, const ModuleInfo* mi, uint64_t* base_ptr, uint64_t image_src, uint64_t image_size) {
    uint64_t slot_base = 0;
    uint64_t total_size = ((mi->bss + mi->bss_size) + 0xFFF) & ~0xFFFull;
    if (total_size > kNroSlotStride) fatal("dynamic NRO %s too large (%llx)", mi->name, (unsigned long long)total_size);

    {
        std::lock_guard lk(g_mod_lock);
        size_t slot = kNroMaxSlots;
        if (base_ptr) {
            for (auto it = g_retired_nros.begin(); it != g_retired_nros.end(); ++it) {
                if (it->base_ptr == base_ptr) {
                    slot = it->slot;
                    reclaim_retired_nro_locked(*it);
                    g_retired_nros.erase(it);
                    g_nro_slot_used[slot] = true;
                    break;
                }
            }
        }
        for (size_t attempt = 0; attempt < 2 && slot == kNroMaxSlots; ++attempt) {
            for (size_t i = 0; i < kNroMaxSlots; i++) {
                size_t cand = (g_next_nro_slot + i) % kNroMaxSlots;
                if (!g_nro_slot_used[cand]) {
                    slot = cand;
                    g_nro_slot_used[slot] = true;
                    g_next_nro_slot = (slot + 1) % kNroMaxSlots;
                    break;
                }
            }
            if (slot == kNroMaxSlots && !g_retired_nros.empty()) {
                reclaim_retired_nro_locked(g_retired_nros.front());
                g_retired_nros.erase(g_retired_nros.begin());
            }
        }
        if (slot == kNroMaxSlots) fatal("out of dynamic NRO slots");
        slot_base = kNroRegionBase + slot * kNroSlotStride;

        if (!commit(slot_base, total_size)) fatal("cannot commit dynamic NRO %s at %llx", mi->name, (unsigned long long)slot_base);
        uint64_t copy_len = std::min<uint64_t>(mi->data + mi->data_size, image_size);
        std::memcpy(reinterpret_cast<void*>(slot_base), reinterpret_cast<const void*>(image_src), size_t(copy_len));
        if (total_size > copy_len)
            std::memset(reinterpret_cast<void*>(slot_base + copy_len), 0, size_t(total_size - copy_len));

        if (base_ptr) *base_ptr = slot_base;

        vm_set(slot_base + mi->text, mi->text_size, kMemCode, 5);
        vm_set(slot_base + mi->ro, mi->ro_size, kMemCode, 1);
        vm_set(slot_base + mi->data, total_size - mi->data, kMemCodeData, 3);

        uint64_t text_span = mi->text_size;
        for (size_t k = 0; k < mi->func_count; k++) {
            if (mi->funcs[k].offset + 4 > text_span && mi->funcs[k].offset < total_size)
                text_span = mi->funcs[k].offset + 4;
        }
        Fn* table = new Fn[text_span / 4]();
        for (size_t k = 0; k < mi->func_count; k++) {
            if (mi->funcs[k].offset < text_span) table[mi->funcs[k].offset / 4] = mi->funcs[k].fn;
        }

        size_t fast_idx = kMaxFastModules;
        size_t cur_n = g_fast_count.load(std::memory_order_relaxed);
        for (size_t k = 0; k < cur_n; k++) {
            if (g_fast[k].load(std::memory_order_relaxed) == nullptr) {
                fast_idx = k;
                break;
            }
        }
        if (fast_idx == kMaxFastModules) {
            if (cur_n >= kMaxFastModules) fatal("g_fast full");
            fast_idx = cur_n;
        }
        LoadedModule lm{mi, slot_base, total_size, table};
        auto* fslot = new FastSlot{lm, text_span};
        g_fast[fast_idx].store(fslot, std::memory_order_release);
        if (fast_idx >= cur_n) g_fast_count.store(fast_idx + 1, std::memory_order_release);

        g_modules.push_back(lm);

        DynamicNroRecord rec;
        rec.slot = slot;
        rec.fast_idx = fast_idx;
        rec.fast_slot = fslot;
        rec.base = slot_base;
        rec.size = total_size;
        rec.base_ptr = base_ptr;
        rec.info = mi;
        rec.table = table;

        // Export symbols defined by this NRO (without clobbering existing main/sdk globals).
        for (size_t k = 0; k < mi->symbol_count; k++) {
            const Symbol& s = mi->symbols[k];
            if (s.imported || !s.name[0] || s.bind == 0) continue;
            if (g_exports.find(s.name) == g_exports.end()) {
                g_exports[s.name] = slot_base + s.value;
                rec.exported_names.emplace_back(s.name);
            }
        }

        // Apply relocations.
        size_t hle = 0, linked = 0, missing = 0;
        for (size_t k = 0; k < mi->reloc_count; k++) {
            const Reloc& r = mi->relocs[k];
            uint64_t* slot_ptr = reinterpret_cast<uint64_t*>(slot_base + r.offset);
            if (r.type == R_AARCH64_RELATIVE) {
                *slot_ptr = slot_base + uint64_t(r.addend);
                continue;
            }
            if (r.type != R_AARCH64_GLOB_DAT && r.type != R_AARCH64_JUMP_SLOT && r.type != R_AARCH64_ABS64) continue;
            const Symbol& s = mi->symbols[r.sym];
            uint64_t target = 0;
            // DSO-private runtime symbols defined by this NRO must bind locally so DT_FINI/__cxa_atexit
            // track and destroy this NRO's own static objects on unload.
            bool force_local = !s.imported && (s.bind == 0 || std::strcmp(s.name, "__dso_handle") == 0 ||
                                               std::strcmp(s.name, "__cxa_atexit") == 0 ||
                                               std::strcmp(s.name, "__cxa_finalize") == 0);
            if (force_local) {
                target = slot_base + s.value;
                linked++;
            }
            if (!target && (s.type == 2 || s.imported)) {
                if (hle_lookup(s.name)) {
                    target = hle_address(s.name);
                    hle++;
                }
            }
            if (!target) {
                target = find_symbol(s.name);
                if (target) linked++;
            }
            if (!target && !s.imported) target = slot_base + s.value;
            if (!target) {
                if (s.type == 2 || s.type == 0) target = hle_address(s.name);
                missing++;
            }
            *slot_ptr = target + uint64_t(r.addend);
        }

        uint64_t dt_init = 0, dt_fini = 0;
        parse_nro_dynamic_init_fini(slot_base, total_size, dt_init, dt_fini);
        rec.dt_init = dt_init;
        rec.dt_fini = dt_fini;

        g_dynamic_nros.push_back(std::move(rec));
        crash_recovery::set_active_nro(mi->name);
        log("ro: loaded dynamic NRO %s at %llx (%llu funcs, %zu hle, %zu linked, %zu unresolved, dt_init=%llx, dt_fini=%llx, %llu inits)",
            mi->name, (unsigned long long)slot_base, (unsigned long long)mi->func_count, hle, linked, missing,
            (unsigned long long)dt_init, (unsigned long long)dt_fini, (unsigned long long)mi->init_count);
    }

    // Run DT_INIT (which calls __nnmusl_init_dso and then init_array on Switch NROs),
    // falling back to manual init_array if DT_INIT is absent.
    uint64_t dt_init = 0;
    {
        std::lock_guard lk(g_mod_lock);
        for (const auto& rec : g_dynamic_nros) {
            if (rec.base == slot_base) {
                dt_init = rec.dt_init;
                break;
            }
        }
    }
    if (dt_init) {
        call_preserving_regs(c, slot_base + dt_init);
    } else {
        for (size_t k = 0; k < mi->init_count; k++) {
            uint64_t fn_off = mi->init_array[k];
            if (fn_off) call_preserving_regs(c, slot_base + fn_off);
        }
    }
    return slot_base;
}

void unload_dynamic_module(CPU& c, uint64_t base) {
    if (!base) return;
    const ModuleInfo* mi = nullptr;
    uint64_t dt_fini = 0;
    {
        std::lock_guard lk(g_mod_lock);
        for (const auto& rec : g_dynamic_nros) {
            if (rec.base == base) {
                mi = rec.info;
                dt_fini = rec.dt_fini;
                break;
            }
        }
    }
    if (!mi) return;
    if (dt_fini) {
        call_preserving_regs(c, base + dt_fini);
    } else {
        for (size_t k = mi->fini_count; k-- > 0;) {
            uint64_t fn_off = mi->fini_array[k];
            if (fn_off) call_preserving_regs(c, base + fn_off);
        }
    }
    nvn::gpu_sync_and_trim();
    std::lock_guard lk(g_mod_lock);
    for (auto it = g_dynamic_nros.begin(); it != g_dynamic_nros.end(); ++it) {
        if (it->base != base) continue;
        for (const auto& name : it->exported_names) g_exports.erase(name);
        DynamicNroRecord rec = std::move(*it);
        g_dynamic_nros.erase(it);
        g_retired_nros.push_back(std::move(rec));
        while (g_retired_nros.size() > kMaxRetiredNros) {
            reclaim_retired_nro_locked(g_retired_nros.front());
            g_retired_nros.erase(g_retired_nros.begin());
        }
        log("ro: unloading dynamic NRO %s at %llx (deferred reclaim, %zu retired)", rec.info->name,
            (unsigned long long)base, g_retired_nros.size());
        crash_recovery::set_active_nro(g_dynamic_nros.empty() ? "" : g_dynamic_nros.back().info->name);
        break;
    }
}

}  // namespace nx
