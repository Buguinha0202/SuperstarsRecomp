// Mario Party Superstars (01006FE013472000, 1.0.0): game integration for SwitchGamesRecomp.
#include <chrono>
#include <cmath>
#include <nx/game.h>
#include <nx/gamelib.h>
#include <nx/runtime.h>

namespace nx {

namespace {

void mps_cxa_throw(CPU& c) {
    // 1. main_003030C0 intentionally throws a dummy exception right after nnMain starts to warm up libunwind,
    //    and expects to land immediately at main+0x303100 with w1 == 1 (catch-all selector).
    const uint64_t main_base = game_lib().main->base;
    if (c.x[30] == main_base + 0x303100ull) {
        log("mps: bypassed startup C++ unwind warm-up throw at main+0x303100");
        c.x[1] = 1;
        return;
    }
    // 2. Bezel Engine (bex::Fiber::Change / Sleep at main+0x12fea0..0x12ff40) throws a C++ exception
    //    when a fiber is cancelled on scene transitions; caught by fiber_entry_proc to cleanly unwind and finish the fiber.
    if (c.x[30] >= main_base + 0x12fea0ull && c.x[30] <= main_base + 0x12ff40ull) {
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
void mps_ldn_scan(CPU& c) {
    // Scan(NetworkInfo* out, int* outCount, int maxCount, ...) -> Result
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
void mps_swkbd_show(CPU& c) {
    // ShowKeyboard(String* out, const ShowKeyboardArg& arg) -> Result (cancelled: module 141 desc 1)
    // Writing a short default UTF-16 "Player" avoids empty-name loops if game expects non-empty string on ok,
    // or returning ResultCanceled lets user back out cleanly.
    c.x[0] = (1u << 9) | 141u;
}
void mps_swkbd_bufsize(CPU& c) { c.x[0] = 0x10000; }

// Keep Bezel Engine's Dynamic Resolution Scaler locked at 100% on PC so boards (hsbd01..05), minigames (hsmg*),
// and close-up character shots never drop to 360p/450p during pipeline compiles or heavier frames.
void mps_drs_set_enabled(CPU& c) {
    // nn::bezel::GraphicsSystem::SetDynamicResolutionEnabled(this=x0, type=w1, enabled=w2)
    // Verified in main_00664DE8 / main_007168DC: drs = *(uint64_t*)(x0 + 0x7718),
    // entry = drs + (uint32_t(w1) << 5), lowest_limit at +0x38, enabled at +0x3c.
    if (c.x[0]) {
        uint64_t drs = ld<uint64_t>(c.x[0] + 0x7718);
        if (drs) {
            uint64_t entry = drs + (uint64_t(uint32_t(c.x[1])) << 5);
            st<float>(entry + 0x38, 1.0f);
            st<uint8_t>(entry + 0x3c, 0);
        }
    }
    static bool logged = false;
    if (!logged) {
        logged = true;
        log("mps: disabled Bezel Dynamic Resolution Scaling (locked at 100%% native)");
    }
}

void mps_drs_set_lowest_limit(CPU& c) {
    // nn::bezel::GraphicsSystem::SetDynamicResolutionLowestLimit(this=x0, type=w1, limit=s0)
    if (c.x[0]) {
        uint64_t drs = ld<uint64_t>(c.x[0] + 0x7718);
        if (drs) {
            uint64_t entry = drs + (uint64_t(uint32_t(c.x[1])) << 5);
            st<float>(entry + 0x38, 1.0f);
            st<uint8_t>(entry + 0x3c, 0);
        }
    }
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

// nn::ldn (local wireless)
NX_HLE("_ZN2nn3ldn10InitializeEv", mps_ret0);
NX_HLE("_ZN2nn3ldn8FinalizeEv", mps_nop);
NX_HLE("_ZN2nn3ldn8GetStateEv", mps_ret0);
NX_HLE("_ZN2nn3ldn15OpenAccessPointEv", mps_ret1);
NX_HLE("_ZN2nn3ldn16CloseAccessPointEv", mps_ret0);
NX_HLE("_ZN2nn3ldn11OpenStationEv", mps_ret1);
NX_HLE("_ZN2nn3ldn12CloseStationEv", mps_ret0);
NX_HLE("_ZN2nn3ldn10DisconnectEv", mps_ret0);
NX_HLE("_ZN2nn3ldn14DestroyNetworkEv", mps_ret0);
NX_HLE("_ZN2nn3ldn4ScanEPNS0_11NetworkInfoEPiiRKNS0_10ScanFilterEi", mps_ldn_scan);
NX_HLE("_ZN2nn3ldn11ScanPrivateEPNS0_11NetworkInfoEPiiRKNS0_10ScanFilterEi", mps_ldn_scan);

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
NX_HLE("_ZN2nn5swkbd18SetInitialTextUtf8EPNS0_15ShowKeyboardArgEPKc", mps_nop);
NX_HLE("_ZN2nn5swkbd25GetRequiredWorkBufferSizeEi", mps_swkbd_bufsize);
NX_HLE("_ZN2nn5swkbd27GetRequiredStringBufferSizeEv", mps_swkbd_bufsize);
NX_HLE("_ZN2nn5swkbd34GetRequiredTextCheckWorkBufferSizeEv", mps_swkbd_bufsize);

// Disable Bezel Dynamic Resolution Scaling on PC (boards/minigames import these from main)
NX_HLE("_ZN2nn5bezel14GraphicsSystem27SetDynamicResolutionEnabledENS0_23RenderingResolutionTypeEb", mps_drs_set_enabled);
NX_HLE("_ZN2nn5bezel14GraphicsSystem31SetDynamicResolutionLowestLimitENS0_23RenderingResolutionTypeEf", mps_drs_set_lowest_limit);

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
}

void renderer_start() {
    log("mps: renderer_start");
}

void first_frame() {
    log("mps: first_frame presented!");
}

void frame_presented(uint64_t /*now_ns*/, int /*present_interval*/) {}

void file_opened(const char* /*path*/) {}

}  // namespace game
}  // namespace nx
