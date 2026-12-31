// Mario Party Superstars (01006FE013472000, 1.0.0 / 1.1.0 / 1.1.1): game integration for SuperstarsRecomp.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <nx/game.h>
#include <nx/gamelib.h>
#include <nx/runtime.h>
#include "discord_rpc.h"
#include "lobby_client.h"
#include "openpak_client.h"
#include "nvn/nvn_ultrawide.h"
#include "overlay/overlay.h"
#include "recomp_achievements.h"

namespace nx {

namespace {

std::atomic<bool> g_startup_unwind_done{false};

uint64_t current_guest_fiber(const CPU& c) {
    if (!c.tpidrro) return 0;
    const uint64_t thread_ptr = ld<uint64_t>(c.tpidrro + 0x1F8);
    return thread_ptr ? ld<uint64_t>(thread_ptr + 0x70) : 0;
}

void mps_cxa_throw(CPU& c) {
    const uint64_t main_base = game_lib().main->base;
    // 1. Right after nnMain starts, MPS intentionally throws a dummy exception to warm up libunwind,
    //    and expects to land with w1 == 1 (catch-all selector). Matches v1.0.0 exact site OR first
    //    non-fiber throw during startup on v1.1.0 / v1.1.1.
    const uint64_t fiber = current_guest_fiber(c);
    if (c.x[30] == main_base + 0x303100ull || (!fiber && !g_startup_unwind_done.exchange(true))) {
        g_startup_unwind_done.store(true);
        log("mps: bypassed startup C++ unwind warm-up throw at %s", describe(c.x[30]).c_str());
        c.x[1] = 1;
        return;
    }
    // 2. Bezel Engine (bex::Fiber::Change / Sleep) cancels a fiber on scene transitions via __cxa_throw.
    //    Cooperatively unwind the guest call stack via .eh_frame LSDA so C++ destructors run cleanly
    //    before main_0012F890's catch(...) returns the fiber to svc_fiber.
    //    Works on all versions (v1.0.0 / v1.1.0 / v1.1.1) via active guest fiber check.
    if (fiber != 0 || (c.x[30] >= main_base + 0x12fea0ull && c.x[30] <= main_base + 0x12ff40ull)) {
        c.unwind_exc = c.x[0];
        c.unwinding = 1;
        return;
    }
    fatal("mps: unhandled __cxa_throw at %s", describe(c.x[30]).c_str());
}

void mps_cxa_begin_catch(CPU& c) {
    // Clear unwinding state and return the exception pointer passed in x0.
    c.unwinding = 0;
}

void mps_cxa_end_catch(CPU&) {}

void mps_unwind_resume(CPU& c) {
    c.unwind_exc = c.x[0];
    c.unwinding = 1;
}

void mps_strlen(CPU& c) {
    if (!c.x[0]) {
        static std::atomic<uint32_t> logged_null_strlen{0};
        if (logged_null_strlen.fetch_add(1, std::memory_order_relaxed) < 5)
            log("mps: strlen(NULL) guarded -> 0 (lr=%s)", describe(c.x[30]).c_str());
        c.x[0] = 0;
        return;
    }
    c.x[0] = std::strlen(reinterpret_cast<const char*>(c.x[0]));
}

void mps_ngc_ok(CPU& c) { c.x[0] = 0; }
void mps_ngc_nop(CPU&) {}
void mps_ngc_check(CPU& c) {
    // CheckProfanityWords(uint32_t* outCheckList, uint32_t patterns, const char** words, size_t count) -> Result
    if (c.x[1] && c.x[4]) {
        for (uint64_t i = 0; i < c.x[4]; i++) st<uint32_t>(c.x[1] + i * 4, 0);
    }
    c.x[0] = 0;
}
void mps_ngc_mask(CPU& c) {
    // MaskProfanityWordsInText(int* outCount, char* text, uint32_t patterns) -> Result
    if (c.x[1]) st<int32_t>(c.x[1], 0);
    c.x[0] = 0;
}

std::mutex g_ngc_vt_mu;
uint64_t g_ngc_vt = 0;

uint64_t mps_ngc_vtable() {
    std::lock_guard lk(g_ngc_vt_mu);
    if (g_ngc_vt) return g_ngc_vt;
    const uint64_t vt = kernel_alloc(128, 16);
    if (!vt) return 0;
    const uint64_t fallback = hle_address_or("mps_ngc_ok", mps_ngc_ok);
    for (int i = 0; i < 16; ++i) st<uint64_t>(vt + uint64_t(i) * 8, fallback);
    st<uint64_t>(vt + 0x00, hle_address("_ZN2nn3ngc15ProfanityFilterD1Ev"));
    st<uint64_t>(vt + 0x08, hle_address("_ZN2nn3ngc15ProfanityFilterD2Ev"));
    st<uint64_t>(vt + 0x10, hle_address("_ZN2nn3ngc15ProfanityFilter10InitializeEPvm"));
    st<uint64_t>(vt + 0x18, hle_address("_ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKcm"));
    st<uint64_t>(vt + 0x20, hle_address("_ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPcj"));
    st<uint64_t>(vt + 0x28, hle_address("_ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPDuj"));
    g_ngc_vt = vt;
    return vt;
}

void mps_ngc_ctor(CPU& c) {
    if (c.x[0]) {
        st<uint64_t>(c.x[0], mps_ngc_vtable());
    }
}

void mps_irs_handle(CPU& c) { c.x[0] = 0; }
void mps_irs_status(CPU& c) { c.x[0] = 1; }  // IrCameraStatus_Unsupported (1) / Disconnected (2)
void mps_irs_nop(CPU&) {}
void mps_irs_ok(CPU& c) { c.x[0] = 0; }
void mps_irs_get_states(CPU& c) {
    if (c.x[1]) st<int32_t>(c.x[1], 0);
    c.x[0] = 0;
}

// Preventive offline/stub HLEs for nn::nfp (amiibo), nn::ldn (local wireless), nn::swkbd, nn::friends.
void mps_ret0(CPU& c) { c.x[0] = 0; }
void mps_ret1(CPU& c) { c.x[0] = 1; }
void mps_nop(CPU&) {}
void mps_nfp_list_devices(CPU& c) {
    // ListDevices(DeviceHandle* out, int* outCount, int maxCount) -> Result
    if (c.x[1]) st<int32_t>(c.x[1], 0);
    c.x[0] = 0;
}
void mps_friends_list(CPU& c) {
    // GetFriendList(int* outCount, Friend* out, const Uid& uid, int offset, int count, const FriendFilter&) -> Result
    int32_t written = 0;
    if (openpak::is_active() && c.x[1]) {
        const int32_t offset = int32_t(c.x[3]);
        const int32_t max_cnt = int32_t(c.x[4]);
        if (offset >= 0 && max_cnt > 0) {
            constexpr size_t kFriendSize = 0x200;
            constexpr uint64_t kTitleId = 0x01006FE013472000ULL;
            auto friends = openpak::get_friends();
            auto* base = reinterpret_cast<uint8_t*>(c.x[1]);
            const int64_t now_ts = std::time(nullptr);
            for (size_t i = size_t(offset); i < friends.size() && written < max_cnt; ++i) {
                uint8_t* entry = base + size_t(written) * kFriendSize;
                std::memset(entry, 0, kFriendSize);
                const auto& f = friends[i];
                const uint64_t uid_hi = 1;
                std::memcpy(entry + 0x00, &f.pid, sizeof(uint64_t));
                std::memcpy(entry + 0x08, &uid_hi, sizeof(uint64_t));
                std::memcpy(entry + 0x10, &f.pid, sizeof(uint64_t));
                const size_t nlen = std::min<size_t>(f.username.size(), 32);
                std::memcpy(entry + 0x18, f.username.data(), nlen);
                std::memcpy(entry + 0x40, &kTitleId, sizeof(uint64_t));
                std::memcpy(entry + 0x48, &kTitleId, sizeof(uint64_t));
                std::memcpy(entry + 0x50, &now_ts, sizeof(int64_t));
                std::memcpy(entry + 0x58, &f.presence_status, sizeof(uint32_t));
                entry[0x5C] = f.same_app ? 1 : 0;
                entry[0x128] = 1;
                ++written;
            }
        }
    }
    if (c.x[0]) st<int32_t>(c.x[0], written);
    c.x[0] = 0;
}
void mps_friends_nodata(CPU& c) {
    c.x[0] = 0x480u;  // ResultNoDataInChannel / empty
}
std::mutex g_swkbd_init_mu;
std::unordered_map<uint64_t, std::string> g_swkbd_initial_text;

std::string utf16_guest_to_utf8(uint64_t addr, size_t max_units = 128) {
    std::string out;
    if (!addr) return out;
    for (size_t i = 0; i < max_units; ++i) {
        uint16_t ch = ld<uint16_t>(addr + i * 2);
        if (ch == 0) break;
        if (ch < 0x80) {
            out.push_back(char(ch));
        } else if (ch < 0x800) {
            out.push_back(char(0xC0 | (ch >> 6)));
            out.push_back(char(0x80 | (ch & 0x3F)));
        } else {
            out.push_back(char(0xE0 | (ch >> 12)));
            out.push_back(char(0x80 | ((ch >> 6) & 0x3F)));
            out.push_back(char(0x80 | (ch & 0x3F)));
        }
    }
    return out;
}

void utf8_to_utf16_guest(const std::string& s, uint64_t dst, size_t buf_bytes) {
    if (!dst || buf_bytes < 2) return;
    const size_t max_units = (buf_bytes / 2) - 1;
    size_t out_i = 0;
    for (size_t i = 0; i < s.size() && out_i < max_units;) {
        uint32_t cp = 0;
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            i += 1;
            continue;
        }
        if (cp <= 0xFFFFu) {
            st<uint16_t>(dst + out_i * 2, uint16_t(cp));
            ++out_i;
        } else if (out_i + 1 < max_units) {
            cp -= 0x10000u;
            st<uint16_t>(dst + out_i * 2, uint16_t(0xD800u + (cp >> 10)));
            ++out_i;
            st<uint16_t>(dst + out_i * 2, uint16_t(0xDC00u + (cp & 0x3FFu)));
            ++out_i;
        }
    }
    st<uint16_t>(dst + out_i * 2, 0);
}

void mps_swkbd_set_initial_text_utf8(CPU& c) {
    if (!c.x[0] || !c.x[1]) return;
    std::string text;
    for (size_t i = 0; i < 256; ++i) {
        char ch = static_cast<char>(ld<uint8_t>(c.x[1] + i));
        if (!ch) break;
        text.push_back(ch);
    }
    std::lock_guard lk(g_swkbd_init_mu);
    g_swkbd_initial_text[c.x[0]] = std::move(text);
}

void mps_swkbd_set_initial_text(CPU& c) {
    if (!c.x[0] || !c.x[1]) return;
    std::string text = utf16_guest_to_utf8(c.x[1], 128);
    std::lock_guard lk(g_swkbd_init_mu);
    g_swkbd_initial_text[c.x[0]] = std::move(text);
}

void mps_swkbd_show(CPU& c) {
    // ShowKeyboard(nn::swkbd::String* out, const ShowKeyboardArg& arg) -> Result
    // nn::swkbd::String layout: { void* str; size_t bufSize; }
    const uint64_t out_ptr = c.x[0];
    const uint64_t arg_ptr = c.x[1];
    std::string initial;
    if (arg_ptr) {
        std::lock_guard lk(g_swkbd_init_mu);
        if (auto it = g_swkbd_initial_text.find(arg_ptr); it != g_swkbd_initial_text.end()) {
            initial = it->second;
            g_swkbd_initial_text.erase(it);
        }
    }
    std::string result;
    const bool ok = overlay::show_swkbd("Mario Party Superstars", initial, 32, result);
    if (!ok) {
        c.x[0] = (1u << 9) | 141u;  // nn::swkbd::ResultCanceled
        return;
    }
    if (out_ptr) {
        const uint64_t str_buf = ld<uint64_t>(out_ptr);
        const uint64_t buf_size = ld<uint64_t>(out_ptr + 8);
        if (str_buf && buf_size >= 2) {
            utf8_to_utf16_guest(result, str_buf, size_t(buf_size));
        }
    }
    log("mps: swkbd confirmed (%zu bytes)", result.size());
    c.x[0] = 0;  // ResultSuccess
}
void mps_swkbd_bufsize(CPU& c) { c.x[0] = 0x10000; }

// Keep Bezel Engine's Dynamic Resolution Scaler locked at 100% on PC so boards (hsbd01..05), minigames (hsmg*),
// and close-up character shots never drop to 360p/450p during pipeline compiles or heavier frames.
static void mps_force_drs_off(uint64_t gs_ptr, uint32_t type) {
    // Verified on v1.0.0: drs = *(uint64_t*)(x0 + 0x7718), entry = drs + (type << 5),
    // lowest_limit at +0x38, enabled at +0x3c. Validate pointers defensively for v1.1.x safety.
    if (!gs_ptr || type >= 8) return;
    const uint64_t drs = ld<uint64_t>(gs_ptr + 0x7718);
    if (drs >= 0x10000000ull && drs < 0x8000000000ull && (drs & 7ull) == 0) {
        const uint64_t entry = drs + (uint64_t(type) << 5);
        st<float>(entry + 0x38, 1.0f);
        st<uint8_t>(entry + 0x3c, 0);
    }
}

void mps_drs_set_enabled(CPU& c) {
    // nn::bezel::GraphicsSystem::SetDynamicResolutionEnabled(this=x0, type=w1, enabled=w2)
    mps_force_drs_off(c.x[0], uint32_t(c.x[1]));
    static bool logged = false;
    if (!logged) {
        logged = true;
        log("mps: disabled Bezel Dynamic Resolution Scaling (locked at 100%% native)");
    }
}

void mps_drs_set_lowest_limit(CPU& c) {
    // nn::bezel::GraphicsSystem::SetDynamicResolutionLowestLimit(this=x0, type=w1, limit=s0)
    mps_force_drs_off(c.x[0], uint32_t(c.x[1]));
}

void mps_check_version_over(CPU& c) {
    c.x[0] = 1;
}

void mps_set_menu_net_type(CPU& c) {
    // hs::GameWork::SetMenuNetType(this=x0, GW_NET_TYPE type=w1): 0=Offline, 1=Local, 2=Online
    if (uint32_t(c.x[1]) == 2u && !openpak::is_active()) {
        c.x[1] = 1u;
    }
    if (const uint64_t real_fn = find_symbol("_ZN2hs8GameWork14SetMenuNetTypeENS_11GW_NET_TYPEE")) {
        call(c, real_fn);
    }
}

void mps_hsmn00_push_state(CPU& c) {
    // hsmn00::SequenceHsmn00::PushState(this=x0, STATE_MAIN state=w1): 2=Offline, 3=Local, 4=Online
    const uint32_t st = uint32_t(c.x[1]);
    if (st == 4u) {
        if (openpak::is_active()) {
            log("mps: Online Play selected -> using OpenPak Online");
        } else {
            overlay::set_online_mode(0);
            c.x[1] = 3u;
            log("mps: Online Play selected -> redirecting to Local lobby UI (Relay Server %s:%u)",
                lobby::server_host().c_str(), unsigned(lobby::server_port()));
        }
    } else if (st == 3u) {
        overlay::set_online_mode(1);
        log("mps: Local Play selected -> using Local / Private LAN mode");
    }
    if (const uint64_t real_fn = find_symbol("_ZN6hsmn0014SequenceHsmn009PushStateENS_10STATE_MAINE")) {
        call(c, real_fn);
    }
}

void mps_header_telop_ctor(CPU& c) {
    // hsmn00::UIMenuHeaderTelop(this=x0, TYPE type=w1): 0=Local Play, 1=Online Play
    if (uint32_t(c.x[1]) == 0u && !openpak::is_active() && !lobby::private_mode()) {
        c.x[1] = 1u;
    }
    if (const uint64_t real_fn = find_symbol("_ZN6hsmn0017UIMenuHeaderTelopC1ENS0_4TYPEE")) {
        call(c, real_fn);
    }
}

void mps_set_view_frustum_culling_mode(CPU& c) {
    // Keep native culling mode active so Near/Far/Top/Bottom culling preserves 60 FPS in ultrawide;
    // Left/Right horizontal planes are removed in ViewVolume (6 -> 4 planes) in nvn_ultrawide.cpp.
    if (const uint64_t real_fn =
            find_symbol("_ZN3bex5Model25SetViewFrustumCullingModeEN2nn5bezel22ViewFrustumCullingModeE")) {
        call(c, real_fn);
    }
}

void mps_cam_set_proj_perspective(CPU& c) {
    const uint64_t cam = c.x[0];
    if (const uint64_t real_fn = find_symbol("_ZN2nn5bezel6Camera28SetProjectionPerspectiveFovyEffff")) {
        call(c, real_fn);
    }
    if (nvn::uw_on() && cam) {
        nvn::uw_register_mps_view_volume(cam + 0x290);
    }
}

void mps_bex_cam_set_perspective(CPU& c) {
    const uint64_t bex_cam = c.x[0];
    if (const uint64_t real_fn = find_symbol("_ZN3bex6Camera14SetPerspectiveEffff")) {
        call(c, real_fn);
    }
    if (nvn::uw_on() && bex_cam) {
        if (const uint64_t cam = ld<uint64_t>(bex_cam + 0x18)) {
            nvn::uw_register_mps_view_volume(cam + 0x290);
        }
    }
}

void mps_cam_calc_transform(CPU& c) {
    const uint64_t cam = c.x[0];
    if (const uint64_t real_fn = find_symbol("_ZN2nn5bezel6Camera18CalculateTransformEv")) {
        call(c, real_fn);
    }
    if (nvn::uw_on() && cam) {
        nvn::uw_register_mps_view_volume(cam + 0x290);
    }
}

}  // namespace

NX_HLE("__cxa_throw", mps_cxa_throw);
NX_HLE("__cxa_begin_catch", mps_cxa_begin_catch);
NX_HLE("__cxa_end_catch", mps_cxa_end_catch);
NX_HLE("_Unwind_Resume", mps_unwind_resume);
NX_HLE("strlen", mps_strlen);
NX_HLE("_ZN2nn3ngc15ProfanityFilterC1Ev", mps_ngc_ctor);
NX_HLE("_ZN2nn3ngc15ProfanityFilterC2Ev", mps_ngc_ctor);
NX_HLE("_ZN2nn3ngc15ProfanityFilterD1Ev", mps_ngc_nop);
NX_HLE("_ZN2nn3ngc15ProfanityFilterD2Ev", mps_ngc_nop);
NX_HLE("_ZN2nn3ngc15ProfanityFilter10InitializeEPvm", mps_ngc_ok);
NX_HLE("_ZN2nn3ngc15ProfanityFilter10InitializeEPvmb", mps_ngc_ok);
NX_HLE("_ZN2nn3ngc15ProfanityFilter8FinalizeEv", mps_ngc_nop);
NX_HLE("_ZN2nn3ngc15ProfanityFilter11SetMaskModeENS1_8MaskModeE", mps_ngc_nop);
NX_HLE("_ZN2nn3ngc15ProfanityFilter16SkipAtSignCheckEb", mps_ngc_nop);
NX_HLE("_ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKcm", mps_ngc_check);
NX_HLE("_ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPcj", mps_ngc_mask);
NX_HLE("_ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPDuj", mps_ngc_mask);

NX_HLE("_ZN2nn8irsensor17GetIrCameraHandleERKj", mps_irs_handle);
NX_HLE("_ZN2nn8irsensor10InitializeERKNS0_14IrCameraHandleE", mps_irs_nop);
NX_HLE("_ZN2nn8irsensor8FinalizeERKNS0_14IrCameraHandleE", mps_irs_nop);
NX_HLE("_ZN2nn8irsensor17GetIrCameraStatusERKNS0_14IrCameraHandleE", mps_irs_status);
NX_HLE("_ZN2nn8irsensor18StopImageProcessorERKNS0_14IrCameraHandleE", mps_irs_nop);
NX_HLE("_ZN2nn8irsensor15RunHandAnalysisERKNS0_14IrCameraHandleERKNS0_18HandAnalysisConfigE", mps_irs_ok);
NX_HLE("_ZN2nn8irsensor18RunMomentProcessorERKNS0_14IrCameraHandleERKNS0_21MomentProcessorConfigE", mps_irs_nop);
NX_HLE("_ZN2nn8irsensor22RunClusteringProcessorERKNS0_14IrCameraHandleERKNS0_25ClusteringProcessorConfigE", mps_irs_nop);
NX_HLE("_ZN2nn8irsensor25RunImageTransferProcessorERKNS0_14IrCameraHandleERKNS0_28ImageTransferProcessorConfigEPvm", mps_irs_nop);
NX_HLE("_ZN2nn8irsensor25RunImageTransferProcessorERKNS0_14IrCameraHandleERKNS0_30ImageTransferProcessorExConfigEPvm", mps_irs_nop);
NX_HLE("_ZN2nn8irsensor24GetMomentProcessorStatesEPNS0_20MomentProcessorStateEPiiRKNS0_14IrCameraHandleE", mps_irs_get_states);
NX_HLE("_ZN2nn8irsensor25GetHandAnalysisImageStateEPNS0_22HandAnalysisImageStateEPiilRKNS0_14IrCameraHandleE", mps_irs_get_states);
NX_HLE("_ZN2nn8irsensor28GetClusteringProcessorStatesEPNS0_24ClusteringProcessorStateEPiiRKNS0_14IrCameraHandleE", mps_irs_get_states);
NX_HLE("_ZN2nn8irsensor30GetHandAnalysisSilhouetteStateEPNS0_27HandAnalysisSilhouetteStateEPiilRKNS0_14IrCameraHandleE", mps_irs_get_states);
NX_HLE("_ZN2nn8irsensor30GetImageTransferProcessorStateEPNS0_27ImageTransferProcessorStateEPvmRKNS0_14IrCameraHandleE", mps_irs_ok);

// nn::nfp (amiibo)
NX_HLE("_ZN2nn3nfp10InitializeEv", mps_nop);
NX_HLE("_ZN2nn3nfp8FinalizeEv", mps_nop);
NX_HLE("_ZN2nn3nfp8GetStateEv", mps_ret1);
NX_HLE("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", mps_nfp_list_devices);
NX_HLE("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", mps_ret0);
NX_HLE("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", mps_ret0);
NX_HLE("_ZN2nn3nfp13StopDetectionERKNS0_12DeviceHandleE", mps_ret0);
NX_HLE("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", mps_ret1);
NX_HLE("_ZN2nn3nfp7UnmountERKNS0_12DeviceHandleE", mps_ret0);
NX_HLE("_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", mps_ret0);
NX_HLE("_ZN2nn3nfp21AttachDeactivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", mps_ret0);
NX_HLE("_ZN2nn3nfp9GetNpadIdEPjRKNS0_12DeviceHandleE", mps_ret0);

// nn::ldn (local wireless) is implemented via UDP LAN transport in runtime/src/hle_ldn.cpp.

// nn::friends (offline stubs)
NX_HLE("_ZN2nn7friends13GetFriendListEPiPNS0_6FriendERKNS_7account3UidEiiRKNS0_12FriendFilterE", mps_friends_list);
NX_HLE("_ZN2nn7friends14AddPlayHistoryERKNS_7account3UidERKNS0_26PlayHistoryRegistrationKeyERKNS0_15InAppScreenNameESA_", mps_ret0);
NX_HLE("_ZN2nn7friends14ShowFriendListERKNS_7account3UidE", mps_ret0);
NX_HLE("_ZN2nn7friends18ShowUserDetailInfoERKNS_7account3UidERKNS1_23NetworkServiceAccountIdERKNS0_15InAppScreenNameESA_", mps_ret0);
NX_HLE("_ZN2nn7friends19ShowBlockedUserListERKNS_7account3UidE", mps_ret0);
NX_HLE("_ZN2nn7friends21StartFriendInvitationERKNS_7account3UidEiRKNS0_35FriendInvitationGameModeDescriptionEPKvm", mps_ret0);
NX_HLE("_ZN2nn7friends23StartFacedFriendRequestERKNS_7account3UidE", mps_ret0);
NX_HLE("_ZN2nn7friends25StartSendingFriendRequestERKNS_7account3UidERKNS1_23NetworkServiceAccountIdERKNS0_15InAppScreenNameESA_", mps_ret0);
NX_HLE("_ZN2nn7friends28StartSendingFriendInvitationERKNS_7account3UidEPKNS1_23NetworkServiceAccountIdEiRKNS0_35FriendInvitationGameModeDescriptionEPKvm", mps_ret0);
NX_HLE("_ZN2nn7friends29GetPlayHistoryRegistrationKeyEPNS0_26PlayHistoryRegistrationKeyERKNS_7account3UidEb", mps_ret0);
NX_HLE("_ZN2nn7friends29ShowReceivedFriendRequestListERKNS_7account3UidE", mps_ret0);
NX_HLE("_ZN2nn7friends33ShowMethodsOfSendingFriendRequestERKNS_7account3UidE", mps_ret0);
NX_HLE("_ZN2nn7friends38TryPopFriendInvitationNotificationInfoEPNS_7account3UidEPmPvm", mps_friends_nodata);

// nn::swkbd (software keyboard)
NX_HLE("_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE", mps_swkbd_show);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard4CalcEv", mps_ret0);
NX_HLE("_ZN2nn5swkbd15SetUserWordListEPNS0_15ShowKeyboardArgEPKNS0_8UserWordEi", mps_nop);
NX_HLE("_ZN2nn5swkbd14SetInitialTextEPNS0_15ShowKeyboardArgEPKDs", mps_swkbd_set_initial_text);
NX_HLE("_ZN2nn5swkbd18SetInitialTextUtf8EPNS0_15ShowKeyboardArgEPKc", mps_swkbd_set_initial_text_utf8);
NX_HLE("_ZN2nn5swkbd25GetRequiredWorkBufferSizeEi", mps_swkbd_bufsize);
NX_HLE("_ZN2nn5swkbd27GetRequiredStringBufferSizeEv", mps_swkbd_bufsize);
NX_HLE("_ZN2nn5swkbd34GetRequiredTextCheckWorkBufferSizeEv", mps_swkbd_bufsize);

// Disable Bezel Dynamic Resolution Scaling on PC (boards/minigames import these from main)
NX_HLE("_ZN2nn5bezel14GraphicsSystem27SetDynamicResolutionEnabledENS0_23RenderingResolutionTypeEb", mps_drs_set_enabled);
NX_HLE("_ZN2nn5bezel14GraphicsSystem31SetDynamicResolutionLowestLimitENS0_23RenderingResolutionTypeEf", mps_drs_set_lowest_limit);

// Route in-game Online Play -> Local Wireless lobby UI backed by the Public Server,
// and Local Play -> the same UI backed by Local LAN / Private IP.
NX_HLE("_ZN2hs2ut16CheckVersionOverEPKc", mps_check_version_over);
NX_HLE("_ZN2hs8GameWork14SetMenuNetTypeENS_11GW_NET_TYPEE", mps_set_menu_net_type);
NX_HLE("_ZN6hsmn0014SequenceHsmn009PushStateENS_10STATE_MAINE", mps_hsmn00_push_state);
NX_HLE("_ZN6hsmn0017UIMenuHeaderTelopC1ENS0_4TYPEE", mps_header_telop_ctor);
NX_HLE("_ZN6hsmn0017UIMenuHeaderTelopC2ENS0_4TYPEE", mps_header_telop_ctor);
NX_HLE("_ZN3bex5Model25SetViewFrustumCullingModeEN2nn5bezel22ViewFrustumCullingModeE", mps_set_view_frustum_culling_mode);
NX_HLE("_ZN2nn5bezel6Camera28SetProjectionPerspectiveFovyEffff", mps_cam_set_proj_perspective);
NX_HLE("_ZN3bex6Camera14SetPerspectiveEffff", mps_bex_cam_set_perspective);
NX_HLE("_ZN2nn5bezel6Camera18CalculateTransformEv", mps_cam_calc_transform);

struct MinigameEntry {
    const char* id;
    const char* name;
    const char* category;
};

constexpr MinigameEntry kMinigames[] = {
    // 1 vs. 3 (hsmg101..115)
    {"hsmg101", "Tidal Toss", "1 vs. 3"},
    {"hsmg102", "Boulder Ball", "1 vs. 3"},
    {"hsmg103", "Coconut Conk", "1 vs. 3"},
    {"hsmg104", "Piranha's Pursuit", "1 vs. 3"},
    {"hsmg105", "Tug o' War", "1 vs. 3"},
    {"hsmg106", "Spotlight Swim", "1 vs. 3"},
    {"hsmg107", "Squared Away", "1 vs. 3"},
    {"hsmg108", "Tube It or Lose It", "1 vs. 3"},
    {"hsmg109", "Pogo-a-Go-Go", "1 vs. 3"},
    {"hsmg110", "Tackle Takedown", "1 vs. 3"},
    {"hsmg111", "Archer-ival", "1 vs. 3"},
    {"hsmg112", "GOOOOOOOAL!!", "1 vs. 3"},
    {"hsmg113", "Skewer Scurry", "1 vs. 3"},
    {"hsmg114", "Hide-and-Sneak", "1 vs. 3"},
    {"hsmg115", "Look Away", "1 vs. 3"},
    // 2 vs. 2 (hsmg201..215)
    {"hsmg201", "Dungeon Dash", "2 vs. 2"},
    {"hsmg202", "Eatsa Pizza", "2 vs. 2"},
    {"hsmg203", "Dungeon Duos", "2 vs. 2"},
    {"hsmg204", "Speed Hockey", "2 vs. 2"},
    {"hsmg205", "Cake Factory", "2 vs. 2"},
    {"hsmg206", "Bobsled Run", "2 vs. 2"},
    {"hsmg207", "Handcar Havoc", "2 vs. 2"},
    {"hsmg208", "Etch 'n' Catch", "2 vs. 2"},
    {"hsmg209", "Picking Panic", "2 vs. 2"},
    {"hsmg210", "Balloon Burst", "2 vs. 2"},
    {"hsmg211", "Revers-a-Bomb", "2 vs. 2"},
    {"hsmg212", "Burnstile", "2 vs. 2"},
    {"hsmg213", "Rocky Road", "2 vs. 2"},
    {"hsmg214", "Paint Misbehavin'", "2 vs. 2"},
    {"hsmg215", "Sky Pilots", "2 vs. 2"},
    // 4-Player (hsmg401..449)
    {"hsmg401", "Mushroom Mix-Up", "4-Player"},
    {"hsmg402", "Snowball Summit", "4-Player"},
    {"hsmg403", "Dizzy Dancing", "4-Player"},
    {"hsmg404", "Roll Call", "4-Player"},
    {"hsmg405", "Ice-Rink Risk", "4-Player"},
    {"hsmg406", "Bumper Balls", "4-Player"},
    {"hsmg407", "Hot Rope Jump", "4-Player"},
    {"hsmg408", "Bounce 'n' Trounce", "4-Player"},
    {"hsmg409", "Dinger Derby", "4-Player"},
    {"hsmg410", "Leaf Leap", "4-Player"},
    {"hsmg411", "Monty's Revenge", "4-Player"},
    {"hsmg412", "Shy Guy Says", "4-Player"},
    {"hsmg413", "Crazy Cutters", "4-Player"},
    {"hsmg414", "Tipsy Tourney", "4-Player"},
    {"hsmg415", "Trace Race", "4-Player"},
    {"hsmg416", "Night-Light Fright", "4-Player"},
    {"hsmg417", "Mecha Marathon", "4-Player"},
    {"hsmg418", "Pokey Pummel", "4-Player"},
    {"hsmg419", "Bombs Away", "4-Player"},
    {"hsmg420", "Storm Chasers", "4-Player"},
    {"hsmg421", "Mush Pit", "4-Player"},
    {"hsmg422", "Pushy Penguins", "4-Player"},
    {"hsmg423", "Coney Island", "4-Player"},
    {"hsmg424", "Catch You Letter", "4-Player"},
    {"hsmg425", "Booksquirm", "4-Player"},
    {"hsmg426", "Paths of Peril", "4-Player"},
    {"hsmg427", "Tread Carefully", "4-Player"},
    {"hsmg428", "Bowser's Big Blast", "4-Player"},
    {"hsmg429", "Honeycomb Havoc", "4-Player"},
    {"hsmg430", "Messy Memory", "4-Player"},
    {"hsmg431", "Face-Lift", "4-Player"},
    {"hsmg432", "Bumper Balloon Cars", "4-Player"},
    {"hsmg433", "Cheep Cheep Chase", "4-Player"},
    {"hsmg434", "Bill Blasters", "4-Player"},
    {"hsmg435", "Dark 'n' Crispy", "4-Player"},
    {"hsmg436", "Pit Boss", "4-Player"},
    {"hsmg437", "The Final Countdown", "4-Player"},
    {"hsmg438", "Flash Forward", "4-Player"},
    {"hsmg439", "Sneak 'n' Snore", "4-Player"},
    {"hsmg440", "Slot-Car Derby", "4-Player"},
    {"hsmg441", "Chip-Shot Challenge", "4-Player"},
    {"hsmg442", "Trap Ease Artist", "4-Player"},
    {"hsmg443", "What Goes Up...", "4-Player"},
    {"hsmg444", "Snow Whirled", "4-Player"},
    {"hsmg445", "Rockin' Raceway", "4-Player"},
    {"hsmg446", "Later Skater", "4-Player"},
    {"hsmg447", "Rapid River Race", "4-Player"},
    {"hsmg448", "Manor of Escape", "4-Player"},
    {"hsmg449", "Goomba Spotting", "4-Player"},
    // Sports (hsmg501..503)
    {"hsmg501", "Beach Volley Folly", "Sports"},
    {"hsmg502", "Ice Hockey", "Sports"},
    {"hsmg503", "Shell Soccer", "Sports"},
    // Puzzles (hsmg601..603)
    {"hsmg601", "Mario's Puzzle Party", "Puzzles"},
    {"hsmg602", "Block Star", "Puzzles"},
    {"hsmg603", "Stick and Spin", "Puzzles"},
    // Duel (hsmg701..705)
    {"hsmg701", "Ticktock Hop", "Duel"},
    {"hsmg702", "Vine with Me", "Duel"},
    {"hsmg703", "Spin Doctor", "Duel"},
    {"hsmg704", "Motor Rooter", "Duel"},
    {"hsmg705", "Mass Meteor", "Duel"},
    // Coin (hsmg801..810)
    {"hsmg801", "Hammer Drop", "Coin"},
    {"hsmg802", "Parasol Plummet", "Coin"},
    {"hsmg803", "Cast Aways", "Coin"},
    {"hsmg804", "X-Ray Payday", "Coin"},
    {"hsmg805", "Quicksand Cache", "Coin"},
    {"hsmg806", "River Raiders", "Coin"},
    {"hsmg807", "Money Belts", "Coin"},
    {"hsmg808", "Winner or Dinner", "Coin"},
    {"hsmg809", "Cashapult", "Coin"},
    {"hsmg810", "Puddle Paddle", "Coin"},
    // Item (hsmg901..905)
    {"hsmg901", "Item Minigame", "Item"},
    {"hsmg902", "Item Minigame", "Item"},
    {"hsmg903", "Item Minigame", "Item"},
    {"hsmg904", "Item Minigame", "Item"},
    {"hsmg905", "Item Minigame", "Item"},
};

const MinigameEntry* find_minigame(std::string_view sv) {
    const size_t pos = sv.find("hsmg");
    if (pos == std::string_view::npos || pos + 7 > sv.size()) return nullptr;
    const std::string_view code = sv.substr(pos, 7);
    if (code[4] < '0' || code[4] > '9' || code[5] < '0' || code[5] > '9' || code[6] < '0' || code[6] > '9') {
        return nullptr;
    }
    for (const MinigameEntry& e : kMinigames) {
        if (code == e.id) return &e;
    }
    return nullptr;
}

const char* detect_board(std::string_view sv) {
    const auto has = [&](std::string_view needle) { return sv.find(needle) != std::string_view::npos; };
    if (has("hsbd01.nro")) return nullptr;
    if (has("hsbd05") || has("HSBD05") || has("map05")) return "Horror Land";
    if (has("hsbd04") || has("HSBD04") || has("map04")) return "Yoshi's Tropical Island";
    if (has("hsbd03") || has("HSBD03") || has("map03") || has("hsbd01_map3")) return "Woody Woods";
    if (has("hsbd02") || has("HSBD02") || has("map02")) return "Space Land";
    if (sv == "hsbd01.nx.bea" || has("/hsbd01.nx.bea") || has("\\hsbd01.nx.bea") ||
        has("map01") || has("HSBD01")) {
        return "Peach's Birthday Cake";
    }
    return nullptr;
}

std::string fnv1a_hex(std::string_view s) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::mutex g_rpc_mu;
std::string g_base_details = "Starting up";
std::string g_base_state = "SuperstarsRecomp (PC)";
std::string g_current_board;
bool g_in_board_match = false;
uint64_t g_last_rpc_sync_ns = 0;

void sync_discord_presence() {
    std::string details;
    std::string state;
    {
        std::lock_guard lk(g_rpc_mu);
        details = g_base_details;
        state = g_base_state;
    }
    const nx::lobby::LobbyStatus st = nx::lobby::status();
    if (st.in_room) {
        const std::string prefix = st.is_private ? "Private Online Room" : "Online Lobby";
        const std::string combined = state.empty() ? prefix : (prefix + " • " + state);
        const std::string party_id = st.is_private
                                         ? ("mps_priv_" + fnv1a_hex(st.room_code))
                                         : ("mps_pub_" + st.room_code);
        const int cur_players = st.players > 0 ? st.players : 1;
        const int max_players = st.max_players >= 2 ? st.max_players : 4;
        nx::discord::set_party(party_id.c_str(), cur_players, max_players);
        nx::discord::set_activity(details.c_str(), combined.c_str());
    } else {
        nx::discord::set_party(nullptr, 0, 0);
        nx::discord::set_activity(details.c_str(), state.c_str());
    }
    std::string presence = details;
    if (!state.empty() && state != "SuperstarsRecomp (PC)") {
        if (!presence.empty()) presence += " • ";
        presence += state;
    }
    nx::achievements::set_presence(presence.c_str());
}

namespace game {

const Info kInfo = {
    "mps",
    "Mario Party Superstars",
    0x01006FE013472000ull,
    "com.mpsrecomp.app",
    "private/mps",
    0,
};

void after_init() {
    log("mps: after_init");
    {
        std::lock_guard lk(g_rpc_mu);
        g_base_details = "Starting up";
        g_base_state = "SuperstarsRecomp (PC)";
        g_current_board.clear();
        g_in_board_match = false;
    }
    static bool atexit_registered = false;
    if (!atexit_registered) {
        atexit_registered = true;
        std::atexit(nx::achievements::shutdown);
    }
#ifdef NX_VERSION_STRING
    nx::achievements::init("SuperstarsRecomp", NX_VERSION_STRING);
#else
    nx::achievements::init("SuperstarsRecomp", "0.0.0");
#endif
    sync_discord_presence();
}

void renderer_start() {
    log("mps: renderer_start");
}

void first_frame() {
    log("mps: first_frame presented!");
    {
        std::lock_guard lk(g_rpc_mu);
        g_base_details = "Title Screen";
        g_base_state = "SuperstarsRecomp (PC)";
    }
    sync_discord_presence();
}

void frame_presented(uint64_t now_ns, int /*present_interval*/) {
    nx::achievements::frame();
    nx::poll_mps_achievements();
    if (now_ns - g_last_rpc_sync_ns >= 2'000'000'000ull) {
        g_last_rpc_sync_ns = now_ns;
        sync_discord_presence();
    }
}

void file_opened(const char* path) {
    if (!path || !*path) return;
    std::string_view sv(path);
    const auto has = [&](std::string_view needle) { return sv.find(needle) != std::string_view::npos; };
    bool updated = false;
    {
        std::lock_guard lk(g_rpc_mu);
        if (has("op.nro")) {
            g_in_board_match = false;
            g_current_board.clear();
            g_base_details = "Title Screen";
            g_base_state = "SuperstarsRecomp (PC)";
            updated = true;
        } else if (has("ed.nro")) {
            g_in_board_match = false;
            g_current_board.clear();
            g_base_details = "Watching Credits";
            g_base_state = "Mario Party Superstars";
            updated = true;
        } else if (has("hsbd01.nro")) {
            g_in_board_match = true;
            g_base_details = "Playing Mario Party";
            g_base_state = g_current_board.empty() ? "Board Game" : g_current_board;
            updated = true;
        } else if (const char* board = detect_board(sv)) {
            g_in_board_match = true;
            g_current_board = board;
            g_base_details = "Playing Mario Party";
            g_base_state = board;
            updated = true;
        } else if (const MinigameEntry* mg = find_minigame(sv)) {
            g_base_details = std::string("Playing ") + mg->name;
            const std::string loc = (g_in_board_match && !g_current_board.empty())
                                        ? g_current_board
                                        : std::string("Mt. Minigames");
            g_base_state = std::string(mg->category) + " • " + loc;
            updated = true;
        } else if (has("hsmg1")) {
            g_base_details = "Playing Minigame";
            g_base_state = "1 vs. 3";
            updated = true;
        } else if (has("hsmg2")) {
            g_base_details = "Playing Minigame";
            g_base_state = "2 vs. 2";
            updated = true;
        } else if (has("hsmg4")) {
            g_base_details = "Playing Minigame";
            g_base_state = "4-Player Free-for-All";
            updated = true;
        } else if (has("hsmg")) {
            g_base_details = "Playing Minigame";
            g_base_state = "Mt. Minigames";
            updated = true;
        } else if (has("hsmm")) {
            g_in_board_match = false;
            g_current_board.clear();
            g_base_details = "Mt. Minigames";
            if (has("hsmm01")) g_base_state = "Free Play";
            else if (has("hsmm02")) g_base_state = "Tag Match";
            else if (has("hsmm03")) g_base_state = "Trio Challenge";
            else if (has("hsmm04")) g_base_state = "Sports & Puzzles";
            else if (has("hsmm05")) g_base_state = "Survival";
            else if (has("hsmm06")) g_base_state = "Coin Battle";
            else if (has("hsmm07")) g_base_state = "Daily Challenge";
            else g_base_state = "Choosing a mode";
            updated = true;
        } else if (has("hsmn")) {
            g_in_board_match = false;
            g_current_board.clear();
            g_base_details = "Village Square";
            if (has("hsmn01")) g_base_state = "Party Plaza";
            else if (has("hsmn02")) g_base_state = "Option House";
            else if (has("hsmn03")) g_base_state = "Data House";
            else if (has("hsmn04")) g_base_state = "Toad's Shop";
            else if (has("hsmn05")) g_base_state = "Friend House";
            else g_base_state = "In Menus";
            updated = true;
        }
    }
    if (updated) sync_discord_presence();
}

}  // namespace game
}  // namespace nx
