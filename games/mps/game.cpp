// Mario Party Superstars (01006FE013472000, 1.0.0 / 1.1.0 / 1.1.1): game integration for SuperstarsRecomp.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <nx/game.h>
#include <nx/gamelib.h>
#include <nx/runtime.h>
#include "discord_rpc.h"
#include "overlay/overlay.h"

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
    // 2. Bezel Engine (bex::Fiber::Change / Sleep) throws a C++ exception when a fiber is cancelled on
    //    scene transitions; caught by fiber_entry_proc to cleanly unwind and finish the fiber.
    //    Works on all versions (v1.0.0 / v1.1.0 / v1.1.1) via active guest fiber check.
    if (fiber != 0 || (c.x[30] >= main_base + 0x12fea0ull && c.x[30] <= main_base + 0x12ff40ull)) {
        throw FiberCancelException{};
    }
    fatal("mps: unhandled __cxa_throw at %s", describe(c.x[30]).c_str());
}

void mps_cxa_begin_catch(CPU& c) {
    // Return the exception pointer passed in x0.
}

void mps_cxa_end_catch(CPU&) {}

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
    // GetFriendList(int* outCount, Friend* out, ...) -> Result
    if (c.x[0]) st<int32_t>(c.x[0], 0);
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

// Ultrawide 21:9 / 32:9 support for Bezel Engine's 3D camera:
// Hook nn::bezel::Camera::GetAspectRatio() (reads float at this+0x27c). Only widens fullscreen 16:9 cameras
// (~1.70..1.85) so splitscreen, minimaps, and square shadow-map cameras remain undisturbed.
void mps_camera_get_aspect(CPU& c) {
    float aspect = c.x[0] ? ld<float>(c.x[0] + 0x27c) : (16.0f / 9.0f);
    const int ratio = overlay::aspect_ratio();
    if (ratio > 0 && aspect > 1.70f && aspect < 1.85f) {
        const float wide = (ratio == 2) ? (32.0f / 9.0f) : (64.0f / 27.0f);
        st<float>(c.x[0] + 0x27c, wide);
        aspect = wide;
        static int logged_ratio = 0;
        if (logged_ratio != ratio) {
            logged_ratio = ratio;
            log("mps: Ultrawide camera active (%s, aspect=%.4f)", ratio == 2 ? "32:9" : "21:9", double(wide));
        }
    }
    V128 res = vzero();
    uint32_t bits = 0;
    std::memcpy(&bits, &aspect, sizeof(bits));
    res.u32[0] = bits;
    c.v[0] = res;
}

}  // namespace

NX_HLE("__cxa_throw", mps_cxa_throw);
NX_HLE("__cxa_begin_catch", mps_cxa_begin_catch);
NX_HLE("__cxa_end_catch", mps_cxa_end_catch);
NX_HLE("_ZN2nn3ngc15ProfanityFilterC1Ev", mps_ngc_nop);
NX_HLE("_ZN2nn3ngc15ProfanityFilterC2Ev", mps_ngc_nop);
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
// Ultrawide 21:9 / 32:9 camera aspect ratio hook
NX_HLE("_ZNK2nn5bezel6Camera14GetAspectRatioEv", mps_camera_get_aspect);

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
    nx::discord::set_activity("Starting up", "SuperstarsRecomp (PC)");
}

void renderer_start() {
    log("mps: renderer_start");
}

void first_frame() {
    log("mps: first_frame presented!");
    nx::discord::set_activity("Title Screen", "SuperstarsRecomp (PC)");
}

void frame_presented(uint64_t /*now_ns*/, int /*present_interval*/) {}

void file_opened(const char* path) {
    if (!path || !*path) return;
    std::string_view sv(path);
    const auto has = [&](std::string_view needle) { return sv.find(needle) != std::string_view::npos; };
    if (has("op.nro")) {
        nx::discord::set_activity("Title Screen", "SuperstarsRecomp (PC)");
    } else if (has("ed.nro")) {
        nx::discord::set_activity("Watching Credits", "Mario Party Superstars");
    } else if (has("bd01") || has("BD01")) {
        nx::discord::set_activity("Playing Mario Party", "Yoshi's Tropical Island");
    } else if (has("bd02") || has("BD02")) {
        nx::discord::set_activity("Playing Mario Party", "Space Land");
    } else if (has("bd03") || has("BD03")) {
        nx::discord::set_activity("Playing Mario Party", "Peach's Birthday Cake");
    } else if (has("bd04") || has("BD04")) {
        nx::discord::set_activity("Playing Mario Party", "Woody Woods");
    } else if (has("bd05") || has("BD05")) {
        nx::discord::set_activity("Playing Mario Party", "Horror Land");
    } else if (has("hsbd01.nro")) {
        nx::discord::set_activity("Playing Mario Party", "Board Game");
    } else if (has("hsmg1")) {
        nx::discord::set_activity("Playing Minigame", "4-Player Free-for-All");
    } else if (has("hsmg2")) {
        nx::discord::set_activity("Playing Minigame", "1 vs. 3");
    } else if (has("hsmg4")) {
        nx::discord::set_activity("Playing Minigame", "2 vs. 2");
    } else if (has("hsmg")) {
        nx::discord::set_activity("Playing Minigame", "Mt. Minigames");
    } else if (has("hsmm")) {
        nx::discord::set_activity("Mt. Minigames", "Choosing a mode");
    } else if (has("hsmn")) {
        nx::discord::set_activity("Village Square", "In Menus");
    }
}

}  // namespace game
}  // namespace nx
