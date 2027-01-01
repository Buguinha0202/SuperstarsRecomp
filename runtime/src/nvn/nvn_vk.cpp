// NVN's GPU side on Vulkan (docs/NVN.md, N3): the host device, a VkImage per NVN texture the GPU touches, the
// replay of recorded command lists, and presenting a window texture on the host swapchain.
//
// First version: every submit is recorded into one Vulkan command buffer and waited for (NX_PIPELINED, NX_ASYNC_GPU:
// into a slot's, not waited for, nvn_frames.cpp); image layouts are tracked per image, in submission order. The image
// behind a texture is nvn_image.cpp. On macOS this is MoltenVK: the instance enumerates portability drivers and the
// device enables VK_KHR_portability_subset.
#if !defined(_WIN32)
#include <unistd.h>  // _exit (stdlib.h on Windows)
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <atomic>
#include <tuple>
#include <vector>

#include "crash_recovery.h"
#include "nvn_gpu_pick.h"
#include "nvn_vk.h"
#include "overlay/overlay.h"
#include "nvn_pipeline.h"
#include "nvn_shader_prepare.h"
#include "platform.h"

#include <nx/game.h>

namespace nx::nvn {

using namespace nx::vk;


namespace {

std::recursive_mutex g_gpu;  // the whole GPU side: one submitting thread at a time
bool g_ready = false, g_failed = false;
bool g_shader_prepare_checked = false;
VkInstance g_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_physical = VK_NULL_HANDLE;
VkDevice g_device = VK_NULL_HANDLE;
VkQueue g_queue = VK_NULL_HANDLE;
uint32_t g_family = 0;
VkPhysicalDeviceMemoryProperties g_memory{};
VkCommandPool g_pool = VK_NULL_HANDLE;
VkCommandBuffer g_cb = VK_NULL_HANDLE;
VkFence g_fence = VK_NULL_HANDLE;

VkSurfaceKHR g_surface = VK_NULL_HANDLE;
VkSwapchainKHR g_swapchain = VK_NULL_HANDLE;
std::vector<VkImage> g_sc_images;
VkExtent2D g_sc_extent{};
VkExtent2D g_sc_current{};  // the surface's currentExtent when the swapchain was made (SUBOPTIMAL: did it change?)
VkSurfaceTransformFlagBitsKHR g_sc_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
VkFormat g_sc_format = VK_FORMAT_B8G8R8A8_UNORM;
std::atomic<bool> g_sc_hdr{false};
std::atomic<bool> g_gpu_is_d3d12_wrapper{false};  // the swapchain is RGBA16F scRGB (hdr_wanted and the surface offers it): nvn_hdr.cpp
VkFormat g_sc_sdr_format = VK_FORMAT_B8G8R8A8_UNORM;  // the format without HDR (the fallback when the HDR pass fails)
bool g_colorspace_ext = false;  // VK_EXT_swapchain_colorspace is enabled (asked for only with hdr_wanted)
bool g_fse_ext = false;         // VK_EXT_full_screen_exclusive disallowed on Windows to keep borderless in DWM
VkImageUsageFlags g_sc_usage = 0;  // the swapchain images' usage (make_swapchain)
bool dump_presented() {
    static const bool on = std::getenv("NX_DUMP_PRESENTED") != nullptr;
    return on;
}
VkSemaphore g_acquired = VK_NULL_HANDLE;
VkBool32 g_depth_clip_control = VK_FALSE;
bool g_gpl = false, g_cache_control = false, g_fragment_interlock = false;  // vk_gpl(), vk_pipeline_cache_control(), vk_fragment_interlock()
bool g_dynamic_rendering = false;  // vk_dynamic_rendering(): Vulkan 1.3 dynamicRendering active
bool g_robust_buf2 = false;
uint64_t g_robust_ubo_align = 256, g_robust_ssbo_align = 256;
bool g_bda = false;
struct TrackedBda {
    std::string name;
    uint64_t start = 0, end = 0;
};
std::mutex g_bda_lock;
std::vector<TrackedBda> g_bda_buffers;
AdvancedBlendCaps g_adv_blend{};
VkPhysicalDeviceFeatures g_features{};  // the core features enabled (vk_features())
std::vector<VkDescriptorPool> g_descriptor_pools;
size_t g_descriptor_pool_idx = 0;

// The per-submit upload buffer (nvn_vk.h): one host-visible buffer, bump-allocated, reset at every submit.
VkBuffer g_upload = VK_NULL_HANDLE;
VkDeviceMemory g_upload_memory = VK_NULL_HANDLE;
uint8_t* g_upload_ptr = nullptr;
uint64_t g_upload_size = 0, g_upload_used = 0;
void make_upload_buffer(uint64_t size);

// Commands the Hades bridge intercepts are not in the generated table: ours are loaded here.
PFN_vkEnumerateInstanceExtensionProperties p_enum_instance_ext = nullptr;
PFN_vkCreateInstance p_create_instance = nullptr;
PFN_vkEnumeratePhysicalDevices p_enum_physical = nullptr;
PFN_vkCreateDevice p_create_device = nullptr;

std::atomic<const char*> g_gpu_phase{"idle"};
struct GpuPhaseScope {
    const char* prev;
    explicit GpuPhaseScope(const char* p) : prev(g_gpu_phase.exchange(p, std::memory_order_relaxed)) {}
    ~GpuPhaseScope() { g_gpu_phase.store(prev, std::memory_order_relaxed); }
};
bool g_batch_open = false;
uint32_t g_batch_submits = 0;

#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
PFN_vkGetDeviceFaultInfoEXT p_vkGetDeviceFaultInfoEXT = nullptr;
#endif
#ifdef VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME
PFN_vkCmdSetCheckpointNV p_vkCmdSetCheckpointNV = nullptr;
PFN_vkGetQueueCheckpointDataNV p_vkGetQueueCheckpointDataNV = nullptr;
#endif
struct GpuCheckpointEntry {
    uint32_t seq = 0;
    const char* kind = "";
    char a[20] = {};
    char b[20] = {};
};
constexpr uint32_t kCheckpointRing = 16384;
GpuCheckpointEntry g_checkpoints[kCheckpointRing]{};
uint32_t g_checkpoint_seq = 0;

bool gpu_checkpoints_wanted() {
    auto on = [](const char* name) {
        const char* v = std::getenv(name);
        return v && v[0] && std::strcmp(v, "0") != 0;
    };
    return on("NX_GPU_CHECKPOINTS") || on("MPS_GPU_CHECKPOINTS");
}

}  // namespace

bool g_gpu_checkpoints_on = false;

void gpu_checkpoint(VkCommandBuffer cb, const char* kind, const char* a, const char* b) {
#ifdef VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME
    if (!g_gpu_checkpoints_on || !p_vkCmdSetCheckpointNV || !cb) return;
    GpuCheckpointEntry& e = g_checkpoints[g_checkpoint_seq & (kCheckpointRing - 1u)];
    e.seq = ++g_checkpoint_seq;
    e.kind = kind ? kind : "";
    std::snprintf(e.a, sizeof e.a, "%s", a ? a : "");
    std::snprintf(e.b, sizeof e.b, "%s", b ? b : "");
    p_vkCmdSetCheckpointNV(cb, &e);
#else
    (void)cb;
    (void)kind;
    (void)a;
    (void)b;
#endif
}

// A lost device means the GPU hung (a shader looping for ever): the process ends at once. Submitting more work, or
// waiting, keeps the GPU stuck, and on macOS that froze WindowServer and restarted the machine.
[[noreturn]] void gpu_hung(const char* why) {
    std::string diag;
    uint64_t fault_addr0 = 0;
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    if (p_vkGetDeviceFaultInfoEXT && g_device) {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        VkResult fr = p_vkGetDeviceFaultInfoEXT(g_device, &counts, nullptr);
        if (fr == VK_SUCCESS || fr == VK_INCOMPLETE) {
            std::vector<VkDeviceFaultAddressInfoEXT> addrs(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addrs.empty() ? nullptr : addrs.data();
            info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
            counts.vendorBinarySize = 0;
            VkResult fr2 = p_vkGetDeviceFaultInfoEXT(g_device, &counts, &info);
            if (fr2 == VK_SUCCESS || fr2 == VK_INCOMPLETE) {
                if (!info.description[0]) {
                    log("nvn/vk: device fault query: fr=%d fr2=%d addrs=%u vendors=%u bin=%llu", int(fr), int(fr2),
                        counts.addressInfoCount, counts.vendorInfoCount, (unsigned long long)counts.vendorBinarySize);
                }
                log("nvn/vk: device fault: %s (addrs=%u, vendors=%u)", info.description,
                    counts.addressInfoCount, counts.vendorInfoCount);
                if (info.description[0]) {
                    diag += "; fault=";
                    diag += info.description;
                }
                for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
                    log("nvn/vk: fault address[%u]: type=%d addr=0x%llx prec=%llu", i, int(addrs[i].addressType),
                        (unsigned long long)addrs[i].reportedAddress, (unsigned long long)addrs[i].addressPrecision);
                    if (i == 0) {
                        fault_addr0 = addrs[i].reportedAddress;
                        char abuf[64];
                        std::snprintf(abuf, sizeof abuf, " addr[%d]=0x%llx", int(addrs[i].addressType),
                                      (unsigned long long)addrs[i].reportedAddress);
                        diag += abuf;
                    }
                }
                for (uint32_t i = 0; i < counts.vendorInfoCount; ++i) {
                    log("nvn/vk: fault vendor[%u]: %s code=0x%llx data=0x%llx", i, vendors[i].description,
                        (unsigned long long)vendors[i].vendorFaultCode, (unsigned long long)vendors[i].vendorFaultData);
                    if (i == 0) {
                        char vbuf[96];
                        std::snprintf(vbuf, sizeof vbuf, " vendor=0x%llx:%s",
                                      (unsigned long long)vendors[i].vendorFaultCode, vendors[i].description);
                        diag += vbuf;
                    }
                }
            }
        }
    }
#endif
    uint32_t min_gpu_seq = 0;
#ifdef VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME
    if (p_vkGetQueueCheckpointDataNV && g_queue) {
        uint32_t count = 0;
        p_vkGetQueueCheckpointDataNV(g_queue, &count, nullptr);
        if (count > 0) {
            std::vector<VkCheckpointDataNV> ckpts(count, VkCheckpointDataNV{VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV});
            p_vkGetQueueCheckpointDataNV(g_queue, &count, ckpts.data());
            int shown = 0;
            const uintptr_t base = reinterpret_cast<uintptr_t>(g_checkpoints);
            const uintptr_t end = reinterpret_cast<uintptr_t>(g_checkpoints + kCheckpointRing);
            for (uint32_t i = 0; i < count; ++i) {
                const uintptr_t p = reinterpret_cast<uintptr_t>(ckpts[i].pCheckpointMarker);
                if (p >= base && p < end && (p - base) % sizeof(GpuCheckpointEntry) == 0) {
                    const auto* e = reinterpret_cast<const GpuCheckpointEntry*>(p);
                    if (e->seq > 0 && (min_gpu_seq == 0 || e->seq < min_gpu_seq)) min_gpu_seq = e->seq;
                    log("nvn/vk: checkpoint[%u]: stage=0x%x seq=%u kind=%s a=%s b=%s", i, uint32_t(ckpts[i].stage),
                        e->seq, e->kind ? e->kind : "", e->a, e->b);
                    if (shown < 2) {
                        char cbuf[96];
                        std::snprintf(cbuf, sizeof cbuf, "%s@0x%x:%s(%s,%s)", shown == 0 ? "; ckpt=" : ",",
                                      uint32_t(ckpts[i].stage), e->kind ? e->kind : "", e->a, e->b);
                        diag += cbuf;
                        shown++;
                    }
                } else {
                    log("nvn/vk: checkpoint[%u]: stage=0x%x marker=%p", i, uint32_t(ckpts[i].stage),
                        ckpts[i].pCheckpointMarker);
                }
            }
        }
    }
#endif
    if (min_gpu_seq > 0) {
        const uint32_t lo = min_gpu_seq > 8 ? min_gpu_seq - 8 : 1;
        const uint32_t hi = std::min<uint32_t>(g_checkpoint_seq, min_gpu_seq + 12);
        for (uint32_t s = lo; s <= hi; ++s) {
            const GpuCheckpointEntry& e = g_checkpoints[(s - 1u) & (kCheckpointRing - 1u)];
            if (e.seq == s) {
                log("nvn/vk: ckpt_ctx: seq=%u kind=%s a=%s b=%s%s", e.seq, e.kind ? e.kind : "", e.a, e.b,
                    s == min_gpu_seq ? " <<< GPU" : "");
            }
        }
    }
    {
        const uint32_t total = g_checkpoint_seq;
        const uint32_t n_recent = std::min<uint32_t>(total, 10u);
        for (uint32_t k = n_recent; k > 0; --k) {
            const GpuCheckpointEntry& e = g_checkpoints[(total - k) & (kCheckpointRing - 1u)];
            log("nvn/vk: recent_ckpt[-%u]: seq=%u kind=%s a=%s b=%s", k, e.seq, e.kind ? e.kind : "", e.a, e.b);
        }
    }
    if (g_bda) {
        std::lock_guard lk(g_bda_lock);
        for (const TrackedBda& b : g_bda_buffers) {
            const char* hit = (fault_addr0 && fault_addr0 >= b.start && fault_addr0 < b.end) ? " <<< FAULT IN"
                            : (fault_addr0 && fault_addr0 >= b.end && fault_addr0 < b.end + 0x100000) ? " <<< FAULT AFTER"
                            : "";
            log("nvn/vk: bda: %s [0x%llx .. 0x%llx) (%.2f MiB)%s", b.name.c_str(),
                (unsigned long long)b.start, (unsigned long long)b.end,
                double(b.end - b.start) / double(1ull << 20), hit);
        }
    }
    const GpuImageMemoryStats st = gpu_image_memory_stats();
    const uint64_t vram = gpu_vram_bytes();
    char msg[1024];
    std::snprintf(msg, sizeof msg,
                  "nvn/vk: GPU hang (%s, phase=%s): images %.2f GiB (peak %.2f GiB, %llu live), GPU VRAM %.2f GiB, "
                  "batch=%u/%u, sets=%u, upload=%.2f MB%s — stopping",
                  why, g_gpu_phase.load(std::memory_order_relaxed),
                  double(st.live_bytes) / double(1ull << 30), double(st.peak_bytes) / double(1ull << 30),
                  (unsigned long long)st.live_allocations, double(vram) / double(1ull << 30),
                  g_batch_open ? 1u : 0u, g_batch_submits, frame_descriptor_sets_used(),
                  double(frame_upload_used()) / 1e6, diag.c_str());
    log("%s", msg);
    nx::flush_log(1000);
    crash_recovery::record_fatal(msg);
    crash_recovery::spawn_crash_dialog_now();
    std::fprintf(stderr, "%s\n", msg);
    std::fflush(stderr);
    _exit(4);
}

namespace {

bool check(VkResult r, const char* what) {
    if (r >= 0) return true;
    log("nvn/vk: %s failed (%d)", what, int(r));
    if (r == VK_ERROR_DEVICE_LOST) gpu_hung(what);
    return false;
}

bool has_extension(const std::vector<VkExtensionProperties>& list, const char* name) {
    for (auto& e : list)
        if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

void* g_gipa = nullptr;  // vkGetInstanceProcAddr, for surfaces made later (make_surface)
void* g_gdpa = nullptr;  // vkGetDeviceProcAddr, for FSR 3.1 / DLSS NGX
bool make_surface();

bool init() {
    if (g_ready || g_failed) return g_ready;
    g_failed = true;  // until everything below succeeds
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(plat::vulkan_get_instance_proc_addr());
    if (!gipa) {
        log("nvn/vk: no Vulkan loader");
        return false;
    }
    for (size_t k = 0; k < g_entry_count; k++) *g_entries[k].pfn = gipa(nullptr, g_entries[k].name);
    p_enum_instance_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
    p_create_instance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));

    uint32_t n = 0;
    p_enum_instance_ext(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> iext(n);
    p_enum_instance_ext(nullptr, &n, iext.data());
    std::vector<const char*> exts = {VK_KHR_SURFACE_EXTENSION_NAME, plat::vulkan_surface_extension()};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    if (has_extension(iext, "VK_KHR_portability_enumeration")) {
        exts.push_back("VK_KHR_portability_enumeration");
        ici.flags |= 0x00000001;  // VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
    }
    // HDR output (nvn_hdr.cpp) asks the surface for scRGB: the colour spaces beyond sRGB come with this extension.
    if (hdr_wanted() && has_extension(iext, "VK_EXT_swapchain_colorspace"))
        exts.push_back("VK_EXT_swapchain_colorspace"), g_colorspace_ext = true;
    // Required by NVIDIA DLSS NGX / AMD FSR 3.1 when present.
    if (has_extension(iext, "VK_KHR_get_physical_device_properties2"))
        exts.push_back("VK_KHR_get_physical_device_properties2");
    if (has_extension(iext, "VK_KHR_external_memory_capabilities"))
        exts.push_back("VK_KHR_external_memory_capabilities");
#ifdef _WIN32
    const bool surf_caps2 = has_extension(iext, "VK_KHR_get_surface_capabilities2");
    if (surf_caps2) exts.push_back("VK_KHR_get_surface_capabilities2");
#endif
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = nx::game::kInfo.title;
    app.apiVersion = VK_API_VERSION_1_3;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = uint32_t(exts.size());
    ici.ppEnabledExtensionNames = exts.data();
    if (!check(p_create_instance(&ici, nullptr, &g_instance), "vkCreateInstance")) return false;
    g_gdpa = reinterpret_cast<void*>(gipa(g_instance, "vkGetDeviceProcAddr"));
    for (size_t k = 0; k < g_entry_count; k++)
        if (auto p = gipa(g_instance, g_entries[k].name)) *g_entries[k].pfn = p;
    p_enum_physical = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(g_instance, "vkEnumeratePhysicalDevices"));
    p_create_device = reinterpret_cast<PFN_vkCreateDevice>(gipa(g_instance, "vkCreateDevice"));

    n = 0;
    p_enum_physical(g_instance, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    p_enum_physical(g_instance, &n, gpus.data());
    gpus.resize(n);
    g_physical = pick_physical_device(gpus);  // NX_GPU, default: the first discrete GPU (nvn_gpu_pick.cpp)
    if (!g_physical) {
        log("nvn/vk: no GPU");
        return false;
    }
    VkPhysicalDeviceProperties props{};
    p_vkGetPhysicalDeviceProperties(g_physical, &props);
    p_vkGetPhysicalDeviceMemoryProperties(g_physical, &g_memory);

    g_gipa = reinterpret_cast<void*>(gipa);
    if (!make_surface()) return false;

    p_vkGetPhysicalDeviceQueueFamilyProperties(g_physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    p_vkGetPhysicalDeviceQueueFamilyProperties(g_physical, &n, families.data());
    g_family = UINT32_MAX;
    for (uint32_t k = 0; k < n; k++) {
        VkBool32 present = VK_FALSE;
        p_vkGetPhysicalDeviceSurfaceSupportKHR(g_physical, k, g_surface, &present);
        if ((families[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
            g_family = k;
            break;
        }
    }
    if (g_family == UINT32_MAX) {
        log("nvn/vk: no graphics + present queue");
        return false;
    }

    p_vkEnumerateDeviceExtensionProperties(g_physical, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> dext(n);
    p_vkEnumerateDeviceExtensionProperties(g_physical, nullptr, &n, dext.data());
    std::vector<const char*> dexts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
#ifdef _WIN32
    if (surf_caps2 && has_extension(dext, "VK_EXT_full_screen_exclusive")) {
        dexts.push_back("VK_EXT_full_screen_exclusive");
        g_fse_ext = true;
    }
#endif
    // Features: everything core the GPU has, dynamic rendering (1.3), 8-bit indices (NVN has them), clip-space
    // depth -1..1 (NVN's default depth mode, what Wonder uses), and on MoltenVK the portability subset's own
    // features, which must be enabled to be used.
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT fu8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT};
    VkPhysicalDeviceDepthClipControlFeaturesEXT fclip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    struct {  // VkPhysicalDevicePortabilitySubsetFeaturesKHR, without its header (beta extensions)
        VkStructureType sType = VkStructureType(1000163000);
        void* pNext = nullptr;
        VkBool32 fields[15] = {};
    } fport;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    const bool is_intel_gen9_skylake = (props.vendorID == 0x8086 && (props.deviceID & 0xFF00u) == 0x1900u);
    const char* dyn_env = std::getenv("NX_NO_DYNAMIC_RENDERING");
    const bool no_dyn_render = dyn_env ? (dyn_env[0] != '0') : is_intel_gen9_skylake;
    const bool has_vk13 = props.apiVersion >= VK_API_VERSION_1_3;
    const bool has_vk12 = props.apiVersion >= VK_API_VERSION_1_2;
    void** feat_next = &features.pNext;
    if (has_vk13) {
        *feat_next = &f13;
        feat_next = &f13.pNext;
    }
    if (has_vk12) {
        *feat_next = &f12;
        feat_next = &f12.pNext;
    }
    *feat_next = &f11;
    void** tail = &f11.pNext;
    if (has_extension(dext, "VK_EXT_index_type_uint8")) {
        dexts.push_back("VK_EXT_index_type_uint8");
        *tail = &fu8, tail = &fu8.pNext;
    }
    if (has_extension(dext, "VK_EXT_depth_clip_control")) {
        dexts.push_back("VK_EXT_depth_clip_control");
        *tail = &fclip, tail = &fclip.pNext;
    }
    if (has_extension(dext, "VK_KHR_portability_subset")) {
        dexts.push_back("VK_KHR_portability_subset");
        *tail = &fport, tail = &fport.pNext;
    }
    VkPhysicalDeviceRobustness2FeaturesEXT frob2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    const bool rob2_ext = has_extension(dext, "VK_EXT_robustness2");
    if (rob2_ext) {
        dexts.push_back("VK_EXT_robustness2");
        *tail = &frob2, tail = &frob2.pNext;
    }
    VkPhysicalDeviceBlendOperationAdvancedFeaturesEXT fadv{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BLEND_OPERATION_ADVANCED_FEATURES_EXT};
    const bool adv_ext = std::getenv("NX_NO_ADV_BLEND") == nullptr &&
                         has_extension(dext, "VK_EXT_blend_operation_advanced");
    if (adv_ext) {
        dexts.push_back("VK_EXT_blend_operation_advanced");
        *tail = &fadv, tail = &fadv.pNext;
    }
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT fil{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
    const bool il_ext = std::getenv("NX_NO_INTERLOCK") == nullptr &&
                        has_extension(dext, "VK_EXT_fragment_shader_interlock");
    void** il_link = tail;
    if (il_ext) *tail = &fil, tail = &fil.pNext;
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    VkPhysicalDeviceFaultFeaturesEXT ffault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    const bool fault_ext = has_extension(dext, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    void** fault_link = tail;
    if (fault_ext) *tail = &ffault, tail = &ffault.pNext;
#endif
    // VK_EXT_graphics_pipeline_library (nvn_pipeline.cpp): last in the chain, so it can be unlinked again when unused.
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT fgpl{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    const bool gpl_ext = has_extension(dext, "VK_EXT_graphics_pipeline_library") &&
                         has_extension(dext, "VK_KHR_pipeline_library");
    void** gpl_link = tail;
    if (gpl_ext) *tail = &fgpl, tail = &fgpl.pNext;
    p_vkGetPhysicalDeviceFeatures2(g_physical, &features);
    const bool want_dynamic_rendering = has_vk13 && !no_dyn_render && (f13.dynamicRendering != VK_FALSE);
    if (has_vk13 && !want_dynamic_rendering) f13.dynamicRendering = VK_FALSE;
    if (il_ext && fil.fragmentShaderPixelInterlock) {
        g_fragment_interlock = true;
        fil.fragmentShaderSampleInterlock = VK_FALSE;
        fil.fragmentShaderShadingRateInterlock = VK_FALSE;
        dexts.push_back("VK_EXT_fragment_shader_interlock");
    } else if (il_ext) {
        *il_link = fil.pNext;
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
        if (fault_link == &fil.pNext) fault_link = il_link;
#endif
        if (gpl_link == &fil.pNext) gpl_link = il_link;
        if (tail == &fil.pNext) tail = il_link;
    }
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    bool fault_enabled = false;
    if (fault_ext && ffault.deviceFault) {
        ffault.deviceFaultVendorBinary = VK_FALSE;
        dexts.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        fault_enabled = true;
    } else if (fault_ext) {
        *fault_link = ffault.pNext;
        if (gpl_link == &ffault.pNext) gpl_link = fault_link;
        if (tail == &ffault.pNext) tail = fault_link;
    }
#endif
    const bool nv_ckpt_wanted = gpu_checkpoints_wanted();
#ifdef VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME
    const bool nv_ckpt_ext =
        nv_ckpt_wanted && has_extension(dext, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
    if (nv_ckpt_ext) dexts.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
#endif
    log("nvn/vk: VK_EXT_fragment_shader_interlock %s", g_fragment_interlock ? "active (pixel interlock)" : "off");
    std::string driver_desc;
    {
        // NX_GPL=0: off; NX_GPL=1: on (even without fast linking); default: on with graphicsPipelineLibrary and
        // fast linking (without it a link may cost a compile, and the old path is no worse), except on AMD's
        // proprietary driver. There, running GPL and non-GPL builds from the same exe breaks whichever runs second:
        // GPL after non-GPL draws the lit scene as black silhouettes, non-GPL after GPL hangs the GPU at boot. The
        // driver keeps it per exe path across runs and builds (its own shader cache, not ours: it survived our
        // cache files moved aside, a separate pipeline cache, a specialization constant, a renamed entry point,
        // distinct static state and a distinct VkApplicationInfo engine). An in-place update of an existing install
        // would hit it, so GPL is opt-in there until the cause is known. GPL alone on an exe path renders right.
        // On Linux's AMD drivers (RADV, RX 9070 XT, 0.4.0) GPL draws dark patches on the course ground and fences
        // until the camera passes them, and the picture flashes; NX_GPL=0 is clean at 60 and 120 fps. So GPL is
        // opt-in on every AMD GPU (vendor 0x1002), whatever the driver.
        const char* e = std::getenv("NX_GPL");
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT pgpl{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceDriverProperties pdrv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &pgpl};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &pdrv};
        if (!(gpl_ext && fgpl.graphicsPipelineLibrary)) pdrv.pNext = nullptr;
        p_vkGetPhysicalDeviceProperties2(g_physical, &p2);
        {
            auto trim_str = [](const char* s, size_t max_len) {
                size_t len = 0;
                while (len < max_len && s[len]) ++len;
                while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) --len;
                return std::string(s, len);
            };
            const std::string dname = trim_str(pdrv.driverName, sizeof pdrv.driverName);
            const std::string dinfo = trim_str(pdrv.driverInfo, sizeof pdrv.driverInfo);
            if (!dname.empty() && !dinfo.empty())
                driver_desc = dname + " " + dinfo;
            else if (!dname.empty() || !dinfo.empty())
                driver_desc = dname.empty() ? dinfo : dname;
            else {
                char hex[32];
                std::snprintf(hex, sizeof hex, "0x%x", props.driverVersion);
                driver_desc = hex;
            }
        }
        const bool amd = p2.properties.vendorID == 0x1002;
        const bool wanted = e ? e[0] != '0' : !amd;
        const bool forced = e && e[0] == '1';
        g_gpl = wanted && gpl_ext && fgpl.graphicsPipelineLibrary && want_dynamic_rendering &&
                (pgpl.graphicsPipelineLibraryFastLinking || forced);
        {
            char extra[64];
            std::snprintf(extra, sizeof extra, " (Vk %u.%u, GPL=%d, pipelined=%d)",
                          VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                          g_gpl ? 1 : 0, pipelined() ? 1 : 0);
            driver_desc += extra;
        }
        g_cache_control = has_vk13 && f13.pipelineCreationCacheControl;
        log("nvn/vk: graphics pipeline library: extension %u, feature %u, fast linking %u, independent "
            "interpolation %u: %s; pipelineCreationCacheControl %u",
            gpl_ext ? 1u : 0u, fgpl.graphicsPipelineLibrary, pgpl.graphicsPipelineLibraryFastLinking,
            pgpl.graphicsPipelineLibraryIndependentInterpolationDecoration,
            g_gpl ? "used" : !wanted ? (e ? "off (NX_GPL=0)" : "off by default on AMD GPUs (NX_GPL=1: on)") : "not used",
            g_cache_control ? 1u : 0u);
        if (g_gpl) {
            dexts.push_back("VK_KHR_pipeline_library");
            dexts.push_back("VK_EXT_graphics_pipeline_library");
        } else if (gpl_ext) {
            *gpl_link = nullptr;  // not enabled: its feature struct must not reach vkCreateDevice
            tail = gpl_link;
        }
    }
    // Optional extensions used by NVIDIA DLSS (NGX) and AMD FSR 3.1 when exposed by the driver.
    for (const char* ext : {"VK_NVX_binary_import", "VK_NVX_image_view_handle", "VK_KHR_push_descriptor",
                            "VK_KHR_buffer_device_address"}) {
        if (has_extension(dext, ext)) dexts.push_back(ext);
    }
    // Of 1.1 and 1.2, only what the translated shaders, samplers, and temporal upscalers use:
    // shaderDrawParameters, samplerMirrorClampToEdge, descriptor indexing / non-uniform indexing, plus
    // float16/16bit storage/BDA for DLSS/FSR3 when supported.
    VkBool32 mirror_clamp = f12.samplerMirrorClampToEdge, draw_params = f11.shaderDrawParameters;
    VkBool32 shader_f16 = f12.shaderFloat16, bda = f12.bufferDeviceAddress, s16 = f11.storageBuffer16BitAccess;
    VkBool32 di = f12.descriptorIndexing;
    VkBool32 di_ia = f12.shaderInputAttachmentArrayDynamicIndexing;
    VkBool32 di_utb = f12.shaderUniformTexelBufferArrayDynamicIndexing;
    VkBool32 di_stb = f12.shaderStorageTexelBufferArrayDynamicIndexing;
    VkBool32 di_ub_nu = f12.shaderUniformBufferArrayNonUniformIndexing;
    VkBool32 di_si_nu = f12.shaderSampledImageArrayNonUniformIndexing;
    VkBool32 di_sb_nu = f12.shaderStorageBufferArrayNonUniformIndexing;
    VkBool32 di_im_nu = f12.shaderStorageImageArrayNonUniformIndexing;
    VkBool32 di_rt = f12.runtimeDescriptorArray;
    f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, f12.pNext};
    f12.samplerMirrorClampToEdge = mirror_clamp;
    f12.shaderFloat16 = shader_f16;
    f12.bufferDeviceAddress = bda;
    f12.descriptorIndexing = di;
    f12.shaderInputAttachmentArrayDynamicIndexing = di_ia;
    f12.shaderUniformTexelBufferArrayDynamicIndexing = di_utb;
    f12.shaderStorageTexelBufferArrayDynamicIndexing = di_stb;
    f12.shaderUniformBufferArrayNonUniformIndexing = di_ub_nu;
    f12.shaderSampledImageArrayNonUniformIndexing = di_si_nu;
    f12.shaderStorageBufferArrayNonUniformIndexing = di_sb_nu;
    f12.shaderStorageImageArrayNonUniformIndexing = di_im_nu;
    f12.runtimeDescriptorArray = di_rt;
    f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, f11.pNext};
    f11.shaderDrawParameters = draw_params;
    f11.storageBuffer16BitAccess = s16;
    log("nvn/vk: samplerMirrorClampToEdge %u, shaderDrawParameters %u", mirror_clamp, draw_params);
    g_depth_clip_control = fclip.depthClipControl;
    g_features = features.features;
    {
        const char* rp = std::getenv("NX_ROBUST_PAD");
        const bool rp_wanted = !(rp && rp[0] == '0');
        g_robust_buf2 = rp_wanted && rob2_ext && frob2.robustBufferAccess2 && g_features.robustBufferAccess;
        if (g_robust_buf2) {
            VkPhysicalDeviceRobustness2PropertiesEXT prob2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &prob2};
            p_vkGetPhysicalDeviceProperties2(g_physical, &p2);
            g_robust_ubo_align = std::max<uint64_t>(prob2.robustUniformBufferAccessSizeAlignment, 16);
            g_robust_ssbo_align = std::max<uint64_t>(prob2.robustStorageBufferAccessSizeAlignment, 16);
            log("nvn/vk: VK_EXT_robustness2 active (ubo align %llu, ssbo align %llu)",
                (unsigned long long)g_robust_ubo_align, (unsigned long long)g_robust_ssbo_align);
        }
    }
    if (adv_ext) {
        VkPhysicalDeviceBlendOperationAdvancedPropertiesEXT padv{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BLEND_OPERATION_ADVANCED_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &padv};
        p_vkGetPhysicalDeviceProperties2(g_physical, &p2);
        if (padv.advancedBlendMaxColorAttachments > 0) {
            g_adv_blend.supported = true;
            g_adv_blend.max_attachments = padv.advancedBlendMaxColorAttachments;
            g_adv_blend.independent_blend = padv.advancedBlendIndependentBlend != VK_FALSE;
            g_adv_blend.non_premult_src = padv.advancedBlendNonPremultipliedSrcColor != VK_FALSE;
            g_adv_blend.non_premult_dst = padv.advancedBlendNonPremultipliedDstColor != VK_FALSE;
            g_adv_blend.correlated_overlap = padv.advancedBlendCorrelatedOverlap != VK_FALSE;
            g_adv_blend.all_ops = padv.advancedBlendAllOperations != VK_FALSE;
            g_adv_blend.coherent = fadv.advancedBlendCoherentOperations != VK_FALSE;
            log("nvn/vk: VK_EXT_blend_operation_advanced active (max_att=%u, indep=%u, non_premult=%u/%u, overlap=%u, "
                "all_ops=%u, coherent=%u)",
                g_adv_blend.max_attachments, g_adv_blend.independent_blend ? 1u : 0u,
                g_adv_blend.non_premult_src ? 1u : 0u, g_adv_blend.non_premult_dst ? 1u : 0u,
                g_adv_blend.correlated_overlap ? 1u : 0u, g_adv_blend.all_ops ? 1u : 0u,
                g_adv_blend.coherent ? 1u : 0u);
        }
    }
    // NX_ASTC_DECODE=1|linear|srgb: the CPU decoder even where the GPU has ASTC (to compare the two on one GPU).
    set_astc_native(g_features.textureCompressionASTC_LDR, g_features.textureCompressionBC);
    log("nvn/vk: ASTC %s", astc_native() ? "native" : "decoded to RGBA8 at upload (no textureCompressionASTC_LDR)");
    log("nvn/vk: depthClamp %u, depthBiasClamp %u, depthBounds %u, depth clip control %u (extension %u)",
        g_features.depthClamp, g_features.depthBiasClamp, g_features.depthBounds, g_depth_clip_control,
        has_extension(dext, "VK_EXT_depth_clip_control") ? 1u : 0u);
    log("nvn/vk: portability: format reinterpretation %u, format swizzle %u", fport.fields[2], fport.fields[3]);
    log_device_caps(g_physical, dext);  // nvn_caps.cpp
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dexts.size());
    dci.ppEnabledExtensionNames = dexts.data();
    dci.pNext = &features;
    if (!check(p_create_device(g_physical, &dci, nullptr, &g_device), "vkCreateDevice")) return false;
    g_bda = (bda != VK_FALSE) && (p_vkGetBufferDeviceAddress != nullptr);
    p_vkGetDeviceQueue(g_device, g_family, 0, &g_queue);
    {
        auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_gdpa);
        const bool has_dyn_procs =
            gdpa && gdpa(g_device, "vkCmdBeginRendering") != nullptr && gdpa(g_device, "vkCmdEndRendering") != nullptr;
        g_dynamic_rendering = want_dynamic_rendering && has_dyn_procs;
        if (!g_dynamic_rendering) {
            g_gpl = false;
            log("nvn/vk: dynamicRendering unavailable (Vulkan %u.%u%s): using VkRenderPass fallback",
                VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                no_dyn_render ? (dyn_env ? ", NX_NO_DYNAMIC_RENDERING" : ", Intel Gen9 Skylake") : "");
        }
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
        p_vkGetDeviceFaultInfoEXT =
            (fault_enabled && gdpa) ? reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(gdpa(g_device, "vkGetDeviceFaultInfoEXT")) : nullptr;
#endif
#ifdef VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME
        p_vkCmdSetCheckpointNV =
            (nv_ckpt_ext && gdpa) ? reinterpret_cast<PFN_vkCmdSetCheckpointNV>(gdpa(g_device, "vkCmdSetCheckpointNV")) : nullptr;
        p_vkGetQueueCheckpointDataNV =
            (nv_ckpt_ext && gdpa) ? reinterpret_cast<PFN_vkGetQueueCheckpointDataNV>(gdpa(g_device, "vkGetQueueCheckpointDataNV")) : nullptr;
        g_gpu_checkpoints_on = (p_vkCmdSetCheckpointNV != nullptr && p_vkGetQueueCheckpointDataNV != nullptr);
#else
        g_gpu_checkpoints_on = false;
#endif
        const int fault_ok =
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
            p_vkGetDeviceFaultInfoEXT ? 1 : 0;
#else
            0;
#endif
        log("nvn/vk: hang diagnostics: device_fault=%d, nv_checkpoints=%d (%s)", fault_ok,
            g_gpu_checkpoints_on ? 1 : 0,
            g_gpu_checkpoints_on ? "enabled"
                                 : (nv_ckpt_wanted ? "unsupported" : "off; set NX_GPU_CHECKPOINTS=1"));
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g_family;
    p_vkCreateCommandPool(g_device, &pci, nullptr, &g_pool);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    p_vkAllocateCommandBuffers(g_device, &cai, &g_cb);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    p_vkCreateFence(g_device, &fci, nullptr, &g_fence);
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    p_vkCreateSemaphore(g_device, &sci, nullptr, &g_acquired);

    // A busy submit reached 67 MB (uniforms padded to 4 KB, storage to 64 KB). Android: 128 MB, half, for an 8 GB
    // phone (docs/nvn/android-perf/MEMORY.md: the phone never filled it; big uploads have staging buffers, #72).
#if defined(__ANDROID__)
    make_upload_buffer(128ull << 20);
#else
    // Intel iGPUs (Iris Xe / Gen12) cycle black screens once upload ring offsets cross 128 MiB (#27);
    // cap the ring to 128 MiB on Intel (NX_UPLOAD_RING_MB overrides if needed for bisecting).
    uint64_t upload_mb = props.vendorID == 0x8086 ? 128ull : 256ull;
    if (const char* e = std::getenv("NX_UPLOAD_RING_MB")) {
        int v = std::atoi(e);
        if (v >= 32 && v <= 512) upload_mb = uint64_t(v);
    }
    if (props.vendorID == 0x8086)
        log("nvn/vk: Intel GPU upload ring capped to %llu MiB (#27)", (unsigned long long)upload_mb);
    make_upload_buffer(upload_mb << 20);
#endif
    if (async_gpu())
        frame_init(g_pool, g_family, g_upload, g_upload_ptr, g_upload_size);  // the upload buffer: the slots' ring
    else if (VkDescriptorPool p = make_descriptor_pool())
        g_descriptor_pools.push_back(p);
    log("nvn/vk: %s, Vulkan %u.%u, queue family %u", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
        VK_API_VERSION_MINOR(props.apiVersion), g_family);
    const bool is_dzn = is_d3d12_wrapper_gpu(props.deviceName) || is_d3d12_wrapper_gpu(driver_desc);
    g_gpu_is_d3d12_wrapper.store(is_dzn, std::memory_order_relaxed);
    if (is_dzn)
        log("nvn/vk: WARNING: Microsoft Direct3D12 / Dozen (vulkan_dzn.dll) compatibility wrapper selected (%s / %s); "
            "install the native GPU Vulkan driver or uninstall the Windows OpenCL/OpenGL/Vulkan Compatibility Pack",
            props.deviceName, driver_desc.c_str());
    crash_recovery::set_gpu_info(props.deviceName, driver_desc.c_str());
    g_failed = false;
    g_ready = true;
    return true;
}

// The window's surface, and the swapchain format from what the surface offers: B8G8R8A8_UNORM (the Mac), else
// R8G8B8A8_UNORM (Android surfaces offer no BGRA: a swapchain made with it showed nothing on a Galaxy S23), else the
// first. A new Android window (the app back from home or the lock screen) needs a new surface (gpu_present).
void* g_window = nullptr;
uint64_t g_window_gen = 0;
std::atomic<int> g_vsync_wanted{1};  // set_vsync; the swapchain is re-made when it differs from g_vsync_made
int g_vsync_made = -1;
bool g_high_cap_made = false;

int vsync_mode() {
    static const int forced = [] {
        const char* e = std::getenv("NX_VSYNC");
        if (!e) return std::getenv("NX_FIFO") ? 0 : -1;  // NX_FIFO=1: FIFO, as before
        const std::string v = e;
        return v == "on" ? 0 : v == "fast" ? 1 : v == "adaptive" ? 2 : v == "off" ? 3 : -1;
    }();
    return forced >= 0 ? forced : g_vsync_wanted.load(std::memory_order_relaxed);
}
bool make_surface();
}  // namespace
bool hdr_output() { return g_sc_hdr.load(); }  // HDR output is on: window textures are RGBA16F, the swapchain scRGB
namespace {
bool make_surface() {
    if (g_surface) p_vkDestroySurfaceKHR(g_instance, g_surface, nullptr);
    if (g_window) plat::release_window(g_window);
    g_surface = VK_NULL_HANDLE;
    g_window = plat::create_window();  // waits for a window (Android); the generation is read once it is there
    g_window_gen = plat::window_generation();
    uint64_t surface = 0;
    if (!check(VkResult(plat::vulkan_create_surface(g_instance, g_window, &surface, g_gipa)), "surface")) return false;
    g_surface = reinterpret_cast<VkSurfaceKHR>(surface);
    uint32_t n = 0;
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(g_physical, g_surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(g_physical, g_surface, &n, formats.data());
    auto offered = [&](VkFormat f) {
        for (const VkSurfaceFormatKHR& x : formats)
            if (x.format == f) return true;
        return false;
    };
    g_sc_format = offered(VK_FORMAT_B8G8R8A8_UNORM)   ? VK_FORMAT_B8G8R8A8_UNORM
                  : offered(VK_FORMAT_R8G8B8A8_UNORM) ? VK_FORMAT_R8G8B8A8_UNORM
                  : n                                  ? formats[0].format
                                                       : VK_FORMAT_B8G8R8A8_UNORM;
    g_sc_sdr_format = g_sc_format;
    g_sc_hdr = false;
    if (hdr_wanted()) {
        if (!g_colorspace_ext)
            log("nvn/hdr: no VK_EXT_swapchain_colorspace: HDR output is off");
        else if (present_pass_wanted())  // its pre-rotated draw goes straight to the swapchain (NX_PRESENT_PASS=1)
            log("nvn/hdr: not with the present pass (NX_PRESENT_PASS): HDR output is off");
        else
            for (const VkSurfaceFormatKHR& x : formats)
                if (x.format == VK_FORMAT_R16G16B16A16_SFLOAT && x.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) {
                    g_sc_format = x.format, g_sc_hdr = true;
                    break;
                }
        if (!g_sc_hdr && g_colorspace_ext && !present_pass_wanted())
            log("nvn/hdr: the surface offers no scRGB (RGBA16F, EXTENDED_SRGB_LINEAR) format: is Windows' HDR on for this "
                "display? HDR output is off");
    }
    log("nvn/vk: surface: %u formats offered, swapchain format %d%s", n, int(g_sc_format), g_sc_hdr ? " (scRGB HDR)" : "");
    return true;
}

bool make_swapchain() {
    if (g_swapchain) {
        if (async_gpu()) frame_wait_all();
        p_vkDeviceWaitIdle(g_device);
        frame_reset_present_semaphores();
        present_pass_release();
        overlay::release();
        hdr_release();
        fsr_release();
        fxaa_release();
        frame_gen_release();
        p_vkDestroySwapchainKHR(g_device, g_swapchain, nullptr);
        g_swapchain = VK_NULL_HANDLE;
    }
    VkSurfaceCapabilitiesKHR caps{};
    p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_physical, g_surface, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        uint32_t w = 0, h = 0;
        plat::window_size(w, h);
        extent = {w ? w : 1280, h ? h : 720};
    }
    if (!extent.width || !extent.height) return false;  // minimized
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = g_surface;
    ci.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
    ci.imageFormat = g_sc_format;
    ci.imageColorSpace = g_sc_hdr ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // NX_DUMP_PRESENTED=1 (tests): frame dumps read the swapchain image itself, the overlay included
    if (dump_presented() && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    // The present pass (nvn_present.cpp) draws the picture pre-rotated: the images are in the display's own
    // orientation (portrait on a phone held sideways). Without it the images stay upright (the Mac: identity).
    bool sideways = caps.currentTransform & (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
    bool pass = present_pass_wanted() && !present_pass_failed();
    g_sc_current = caps.currentExtent;
    if (pass && sideways && extent.width > extent.height) std::swap(extent.width, extent.height);
    if (!pass && (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR))
        ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    // Some drivers report maxImageExtent in the other orientation: the larger side bounds both.
    uint32_t most = std::max(caps.maxImageExtent.width, caps.maxImageExtent.height);
    if (most) extent.width = std::min(extent.width, most), extent.height = std::min(extent.height, most);
    ci.imageExtent = extent;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & ci.compositeAlpha))
        for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                              VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
            if (caps.supportedCompositeAlpha & a) {
                ci.compositeAlpha = a;
                break;
            }
    log("nvn/vk: surface %ux%u (current %ux%u), transform %u of %#x, composite alpha %#x of %#x, usage %#x",
        extent.width, extent.height, caps.currentExtent.width, caps.currentExtent.height, unsigned(caps.currentTransform),
        caps.supportedTransforms, unsigned(ci.compositeAlpha), caps.supportedCompositeAlpha,
        caps.supportedUsageFlags);
    // The game paces itself on its vsync event (hle_vi.cpp, 60 Hz): a FIFO present also waited for the display's own
    // refresh, two clocks drifting against each other (stutter near 60 fps, docs/nvn/DEBUG.md #33). MAILBOX never
    // blocks and shows the newest frame at each refresh; else IMMEDIATE (MoltenVK: no display sync in the Metal
    // layer, the macOS compositor still shows whole frames at its refresh), FIFO last. NX_FIFO=1: FIFO (DEBUG.md #62).
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;  // always offered
    uint32_t modes_n = 0;
    p_vkGetPhysicalDeviceSurfacePresentModesKHR(g_physical, g_surface, &modes_n, nullptr);
    std::vector<VkPresentModeKHR> modes(modes_n);
    p_vkGetPhysicalDeviceSurfacePresentModesKHR(g_physical, g_surface, &modes_n, modes.data());
    auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
    // The player's VSync (set_vsync): On FIFO; Fast MAILBOX, else IMMEDIATE (the default, as before); Adaptive
    // FIFO_RELAXED, else FIFO; Off IMMEDIATE, else MAILBOX. Whatever is missing falls back to FIFO.
    const int vsync = vsync_mode();
    const bool high_cap = frame_cap() >= 120 || frame_gen_active();
    if (vsync == 1) {
#ifdef _WIN32
        if (high_cap && has(VK_PRESENT_MODE_IMMEDIATE_KHR))
            ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else
#endif
        if (has(VK_PRESENT_MODE_MAILBOX_KHR))
            ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (has(VK_PRESENT_MODE_IMMEDIATE_KHR))
            ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    } else if (vsync == 2) {
        if (has(VK_PRESENT_MODE_FIFO_RELAXED_KHR)) ci.presentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    } else if (vsync == 3) {
        if (has(VK_PRESENT_MODE_IMMEDIATE_KHR))
            ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (has(VK_PRESENT_MODE_MAILBOX_KHR))
            ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
    }
    g_vsync_made = vsync;
    g_high_cap_made = high_cap;
    static const char* const mode_names[] = {"IMMEDIATE", "MAILBOX", "FIFO", "FIFO_RELAXED"};
    log("nvn/vk: present mode %s (%u modes offered)", ci.presentMode <= 3 ? mode_names[ci.presentMode] : "?", modes_n);
    ci.clipped = VK_TRUE;
#ifdef _WIN32
    struct {
        VkStructureType sType = VkStructureType(1000255000);  // VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT
        const void* pNext = nullptr;
        int fullScreenExclusive = 2;  // VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT
    } fse_info;
    if (g_fse_ext) ci.pNext = &fse_info;
#endif
    if (!check(p_vkCreateSwapchainKHR(g_device, &ci, nullptr, &g_swapchain), "vkCreateSwapchainKHR")) return false;
    g_sc_usage = ci.imageUsage;
    uint32_t n = 0;
    p_vkGetSwapchainImagesKHR(g_device, g_swapchain, &n, nullptr);
    g_sc_images.resize(n);
    p_vkGetSwapchainImagesKHR(g_device, g_swapchain, &n, g_sc_images.data());
    g_sc_extent = extent;
    g_sc_transform = ci.preTransform;
    bool drawn = pass && present_pass_targets(g_sc_format, g_sc_images, extent, ci.preTransform);
    if (pass && !drawn && present_pass_failed()) {  // the pass is out: an upright swapchain for the blit
        log("nvn/vk: present pass failed: swapchain made again for the blit");
        return make_swapchain();
    }
    log("nvn/vk: swapchain %ux%u, %u images, transform %u, %s%s", extent.width, extent.height, n,
        unsigned(ci.preTransform), drawn ? "drawn by the present pass" : "blitted",
        g_fse_ext ? ", FSE disallowed" : "");
    if (g_sc_hdr && !hdr_targets(g_sc_format, g_sc_images, extent)) {
        // Without the pass the scRGB swapchain would show the encoded picture as linear light (far too dark): an SDR
        // swapchain again. The window textures stay RGBA16F; the blit to UNORM clamps them to the SDR picture.
        log("nvn/hdr: no HDR pass: HDR output is off, swapchain made again in SDR");
        g_sc_hdr = false, g_sc_format = g_sc_sdr_format;
        return make_swapchain();
    }
    return true;
}

}  // namespace

void set_vsync(int mode) { g_vsync_wanted.store(mode < 0 || mode > 3 ? 1 : mode); }

void flush_pipeline_cache() {
    std::lock_guard<std::recursive_mutex> lock(g_gpu);
    if (!g_device) return;
    // The GPU lock prevents concurrent pipeline creation while Vulkan serializes the cache.
    pipeline_cache_save(true);
    save_pipeline_keys(true);
}

std::recursive_mutex& gpu_lock() { return g_gpu; }
VkDevice vk_device() { return g_device; }
VkInstance vk_instance() { return g_instance; }
void* vk_gipa() { return g_gipa; }
void* vk_gdpa() { return g_gdpa; }
VkPhysicalDevice vk_physical() { return g_physical; }
VkQueue vk_queue() { return g_queue; }
uint32_t vk_queue_family() { return g_family; }
bool vk_depth_clip_control() { return g_depth_clip_control; }
bool vk_fragment_interlock() { return g_fragment_interlock; }
bool vk_gpl() { return g_gpl; }
bool vk_dynamic_rendering() { return g_dynamic_rendering; }
bool vk_pipeline_cache_control() { return g_cache_control; }
bool vk_robust_buffer_access2() { return g_robust_buf2; }
uint64_t vk_robust_ubo_align() { return g_robust_ubo_align; }
uint64_t vk_robust_ssbo_align() { return g_robust_ssbo_align; }
bool vk_bda() { return g_bda; }
void gpu_track_buffer(const char* name, VkBuffer buf, uint64_t size) {
    if (!g_bda || !g_device || !buf || !size || !p_vkGetBufferDeviceAddress) return;
    VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    ai.buffer = buf;
    uint64_t va = p_vkGetBufferDeviceAddress(g_device, &ai);
    if (!va) return;
    std::lock_guard lk(g_bda_lock);
    g_bda_buffers.push_back({name ? name : "buf", va, va + size});
}
const AdvancedBlendCaps& vk_advanced_blend() { return g_adv_blend; }
const VkPhysicalDeviceFeatures& vk_features() { return g_features; }

const VkPhysicalDeviceMemoryProperties& vk_memory_properties() { return g_memory; }

uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t k = 0; k < g_memory.memoryTypeCount; k++)
        if ((bits >> k) & 1 && (g_memory.memoryTypes[k].propertyFlags & want) == want) return k;
    for (uint32_t k = 0; k < g_memory.memoryTypeCount; k++)
        if ((bits >> k) & 1) return k;
    return 0;
}

Upload upload_alloc(uint64_t size, uint64_t align) {
    if (async_gpu()) return frame_upload_alloc(size, align);
    uint64_t at = (g_upload_used + align - 1) & ~(align - 1);
    if (at + size > g_upload_size) {
        log("nvn/vk: upload buffer full (%llu + %llu bytes)", (unsigned long long)at, (unsigned long long)size);
        at = 0;  // wraps: this submit's earlier data may be overwritten (grow the buffer when this shows)
        replay::dedup_reset();  // shared copies may be among them
    }
    g_upload_used = at + size;
    return {g_upload, at, g_upload_ptr + at};
}

Upload upload(const void* data, uint64_t size, uint64_t align) {
    Upload u = upload_alloc(size, align);
    if (data && size) std::memcpy(u.ptr, data, size);
    return u;
}

VkDescriptorSet descriptor_set(VkDescriptorSetLayout layout) {
    if (async_gpu()) return frame_descriptor_set(layout);
    if (g_descriptor_pools.empty()) {
        if (VkDescriptorPool p = make_descriptor_pool())
            g_descriptor_pools.push_back(p);
        else
            return VK_NULL_HANDLE;
    }
    if (g_descriptor_pool_idx >= g_descriptor_pools.size()) g_descriptor_pool_idx = 0;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_descriptor_pools[g_descriptor_pool_idx];
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkResult r = p_vkAllocateDescriptorSets(g_device, &ai, &set);
    if (r == VK_ERROR_OUT_OF_POOL_MEMORY || r == VK_ERROR_FRAGMENTED_POOL) {
        g_descriptor_pool_idx++;
        if (g_descriptor_pool_idx >= g_descriptor_pools.size()) {
            if (VkDescriptorPool extra = make_descriptor_pool()) {
                g_descriptor_pools.push_back(extra);
                log("nvn/vk: descriptor pool grew to %zu pools", g_descriptor_pools.size());
            }
        }
        if (g_descriptor_pool_idx < g_descriptor_pools.size()) {
            ai.descriptorPool = g_descriptor_pools[g_descriptor_pool_idx];
            set = VK_NULL_HANDLE;
            r = p_vkAllocateDescriptorSets(g_device, &ai, &set);
        }
    }
    if (r != VK_SUCCESS) {
        static uint64_t exh = 0;
        const uint64_t n = ++exh;
        if (n <= 8 || (n & 1023) == 0)
            log("nvn/vk: descriptor pool exhausted (%d, count=%llu)", int(r), (unsigned long long)n);
        return VK_NULL_HANDLE;
    }
    return set;
}

VkDescriptorPool make_descriptor_pool() {
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 65536},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16384},
                                    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65536},
                                    {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 262144},
                                    {VK_DESCRIPTOR_TYPE_SAMPLER, 262144},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4096},
                                    {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1024},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1024},
                                    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 65536}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 32768;
    dpi.poolSizeCount = uint32_t(sizeof sizes / sizeof sizes[0]);
    dpi.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    p_vkCreateDescriptorPool(g_device, &dpi, nullptr, &pool);
    return pool;
}

namespace {

void make_upload_buffer(uint64_t size) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = kUploadUsage | (g_bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0);
    p_vkCreateBuffer(g_device, &bi, nullptr, &g_upload);
    VkMemoryRequirements req{};
    p_vkGetBufferMemoryRequirements(g_device, g_upload, &req);
    VkMemoryAllocateFlagsInfo mafi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    mafi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    if (g_bda) ai.pNext = &mafi;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = upload_memory_type(req.memoryTypeBits);  // nvn_caps.cpp (NX_RING_CACHED)
    p_vkAllocateMemory(g_device, &ai, nullptr, &g_upload_memory);
    p_vkBindBufferMemory(g_device, g_upload, g_upload_memory, 0);
    gpu_track_buffer("upload_ring", g_upload, size);
    void* p = nullptr;
    p_vkMapMemory(g_device, g_upload_memory, 0, VK_WHOLE_SIZE, 0, &p);
    g_upload_ptr = static_cast<uint8_t*>(p);
    g_upload_size = size;
}

bool begin(bool replay = false) {
    if (async_gpu()) return (g_cb = frame_begin(replay)) != VK_NULL_HANDLE;
    p_vkResetCommandBuffer(g_cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return check(p_vkBeginCommandBuffer(g_cb, &bi), "vkBeginCommandBuffer");
}

// Where the submitting thread's time goes, logged with the draw stats, per presented frame: the replay (recording
// into Vulkan), vkQueueSubmit (Metal encoding happens inside it), fences waited for, the rest of gpu_submit (object
// drain, image frees, write-backs), and gpu_present as a whole; bytes through the upload buffer.
struct Timing {
    uint64_t submits = 0, replay_ns = 0, encode_ns = 0, fence_ns = 0, submit_ns = 0, present_ns = 0, upload_bytes = 0;
} g_timing;

void end_and_wait(VkSemaphore wait, VkSemaphore signal) {
    uint64_t t0 = plat::monotonic_ns();
    p_vkEndCommandBuffer(g_cb);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cb;
    if (wait) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &wait;
        si.pWaitDstStageMask = &stage;
    }
    if (signal) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &signal;
    }
    p_vkResetFences(g_device, 1, &g_fence);
    bool queued = check(p_vkQueueSubmit(g_queue, 1, &si, g_fence), "vkQueueSubmit");
    uint64_t t1 = plat::monotonic_ns();
    // 2 s at most: a frame's work takes milliseconds; longer is a shader that does not end.
    if (queued) {
#if defined(__APPLE__)
        constexpr uint64_t kWaitNs = 2'000'000'000ull;
#else
        constexpr uint64_t kWaitNs = 10'000'000'000ull;
#endif
        VkResult w = p_vkWaitForFences(g_device, 1, &g_fence, VK_TRUE, kWaitNs);
        if (w == VK_TIMEOUT) gpu_hung("a submit did not finish in time");
        check(w, "vkWaitForFences");
    }
    frame_times().encode_ns += t1 - t0, frame_times().fence_ns += plat::monotonic_ns() - t1;
}

void log_timing(uint64_t frames) {
    auto ms = [&](uint64_t ns) { return double(ns) / 1e6 / double(frames); };
    static uint64_t last = 0;  // wall clock: the real frame rate
    uint64_t now = plat::monotonic_ns();
    double fps = last ? double(frames) * 1e9 / double(now - last) : 0.0;
    last = now;
    const Timing& t = g_timing;
    uint64_t known = t.replay_ns + t.encode_ns + t.fence_ns;
    log("nvn/vk: per frame over %llu: %.1f fps, %.1f submits, replay %.2f ms, submit (encode) %.2f ms, fence wait "
        "%.2f ms, other %.2f ms, present %.2f ms, upload %.2f MB",
        (unsigned long long)frames, fps, double(t.submits) / double(frames), ms(t.replay_ns), ms(t.encode_ns),
        ms(t.fence_ns), ms(t.submit_ns > known ? t.submit_ns - known : 0), ms(t.present_ns),
        double(t.upload_bytes) / 1e6 / double(frames));
    frame_log(frames);
    creation_log(frames);  // pipelines and ASTC decodes of the window; saves the pipeline cache now and then
    static uint32_t dedup_win = 0;
    if (++dedup_win % 5 == 0) draw_log_stats();
    g_timing = {};
}

// gpu_present's time, whatever way it returns (excluding frame-cap pacing).
struct PresentTimer {
    uint64_t t0 = plat::monotonic_ns();
    uint64_t paced_ns = 0;
    ~PresentTimer() {
        const uint64_t dt = plat::monotonic_ns() - t0;
        g_timing.present_ns += dt > paced_ns ? dt - paced_ns : 0;
    }
};

}  // namespace

uint64_t draw_take_dump_request();          // nvn_draw.cpp

namespace {
std::shared_ptr<const DeferredValues> g_deferred;  // the submit being replayed (replay thread only)

bool coalesce_submits() {
    static const bool enabled = [] {
        const char* e = std::getenv("NX_NO_SUBMIT_COALESCE");
        return !(e && e[0] != '0');
    }();
    return enabled && async_gpu() && !gpu_profile_on() && !zero_draws_on();
}

void gpu_flush_locked(bool wait, bool account_timing = true) {
    if (!g_batch_open) {
        if (wait && async_gpu()) {
            const uint64_t t_in = plat::monotonic_ns();
            const FrameTimes f_in = frame_times();
            frame_wait_all();
            if (account_timing) {
                const FrameTimes f2 = frame_times();
                g_timing.encode_ns += f2.encode_ns - f_in.encode_ns;
                g_timing.fence_ns += f2.fence_ns - f_in.fence_ns;
                g_timing.submit_ns += plat::monotonic_ns() - t_in;
            }
        }
        return;
    }
    const uint64_t t_in = plat::monotonic_ns();
    const FrameTimes f_in = frame_times();
    g_batch_open = false;
    g_batch_submits = 0;
    draw_end_rendering(g_cb);
    g_timing.submits++;
    g_timing.upload_bytes += frame_upload_used();
    const bool has_copy_readbacks = copy_has_readbacks();
    frame_submit(VK_NULL_HANDLE, VK_NULL_HANDLE, draw_take_write_backs(),
                 debug_snapshots_pending() || wait || has_copy_readbacks);
    if (has_copy_readbacks) copy_apply_readbacks();
    draw_end_submit();
    if (account_timing) {
        const FrameTimes f2 = frame_times();
        g_timing.encode_ns += f2.encode_ns - f_in.encode_ns;
        g_timing.fence_ns += f2.fence_ns - f_in.fence_ns;
        g_timing.submit_ns += plat::monotonic_ns() - t_in;
    }
}
}  // namespace
const DeferredValues* current_deferred() { return g_deferred.get(); }

void gpu_flush(bool wait) {
    std::lock_guard lk(g_gpu);
    gpu_flush_locked(wait, true);
}

void gpu_sync_and_trim() {
    worker_finish();
    std::lock_guard lk(g_gpu);
    GpuPhaseScope phase("gpu_sync_and_trim");
    if (!g_device) return;
    gpu_flush_locked(true, false);
    if (async_gpu()) frame_wait_all();
    p_vkDeviceWaitIdle(g_device);
    reclaim_reusable_images_now();
}

void gpu_submit(const std::vector<std::shared_ptr<CmdList>>& lists, std::shared_ptr<const DeferredValues> deferred) {
    std::lock_guard lk(g_gpu);
    GpuPhaseScope phase("gpu_submit");
    g_deferred = std::move(deferred);
    uint64_t t_in = plat::monotonic_ns();
    const FrameTimes f_in = frame_times();
    uint64_t lists_epoch = 0;
    for (auto& l : lists) lists_epoch = std::max(lists_epoch, l->epoch);
    ReplayScope replay(lists_epoch);  // the texture mark (#55, #57), then drain_objects (under the GPU lock, #50)
    if (!init()) return;
    if (!g_shader_prepare_checked) {
        g_shader_prepare_checked = true;
        prepare_shader_catalog();
        prepare_recorded_pipelines();
    }
    // Render targets persist across nvnQueueSubmitCommands on the same NVNqueue (Bezel Engine splits one render pass across many submits).
    static Targets st;
    if (coalesce_submits()) {
        // Keep one Vulkan command buffer open across consecutive nvnQueueSubmitCommands calls until present/sync/finish
        // or safety limits (avoids ~220 WDDM vkQueueSubmit + fence stalls + render pass breaks per frame in Bezel Engine).
        const uint64_t ring_limit = frame_ring_size() / 4;
        if (g_batch_open &&
            ((ring_limit && frame_upload_used() > ring_limit) || frame_descriptor_sets_used() > 24000 ||
             g_batch_submits >= 1024))
            gpu_flush_locked(false, false);
        if (!g_batch_open) {
            if (pipelined()) free_retired_images(frame_completed());
            if (!begin(true)) return;
            draw_begin_submit();
            g_batch_open = true;
            g_batch_submits = 0;
        } else {
            draw_append_submit();
        }
        uint64_t t0 = plat::monotonic_ns();
        const FrameTimes f0 = frame_times();
        const uint64_t binds_before = replay::written_bind_count();
        for (size_t k = 0; k < lists.size(); k++) {
            replay_list(g_cb, st, *lists[k], 0);
            g_cb = frame_cb(g_cb);
        }
        // If this coalesced mini-submit ran compute shaders that write SSBOs, split the Vulkan command buffer now so
        // the GPU executes those compute dispatches in parallel while the CPU replays the rest of the frame's 3D draws.
        // At frame_submit(), only the earlier compute part's fence is waited for (already done -> ~0 ms), while the
        // heavy 3D draws run asynchronously in parallel with the next frame and write-backs remain 100% exact.
        static const bool no_split = std::getenv("NX_PIPELINED_NO_SPLIT") != nullptr;
        if (!no_split && !replay::written_separate() && replay::written_bind_count() > binds_before) {
            g_cb = frame_split(g_cb);
        }
        const FrameTimes f1 = frame_times();
        g_timing.replay_ns += plat::monotonic_ns() - t0 - (f1.encode_ns - f0.encode_ns) - (f1.fence_ns - f0.fence_ns);
        g_batch_submits++;
        const uint64_t dump_req = draw_take_dump_request();
        // Keep compute dispatches coalesced with subsequent draws in the same frame: GPU-to-GPU reads already
        // observe compute writes via written_read() + vkCmdPipelineBarrier, and any CPU sync point (nvnSyncWait,
        // nvnQueueFinish, pool invalidate/finalize, gpu_present) flushes and applies write-backs.
        // Set NX_FLUSH_COMPUTE=1 to restore the old per-dispatch synchronous flush for bisecting.
        static const bool flush_compute = std::getenv("NX_FLUSH_COMPUTE") != nullptr;
        if ((flush_compute && draw_has_write_backs()) || debug_snapshots_pending() || dump_req || copy_has_readbacks()) {
            gpu_flush_locked(false, false);
            if (dump_req) debug_dump_requested(dump_req);
        }
        const FrameTimes f2 = frame_times();
        g_timing.encode_ns += f2.encode_ns - f_in.encode_ns, g_timing.fence_ns += f2.fence_ns - f_in.fence_ns;
        g_timing.submit_ns += plat::monotonic_ns() - t_in;
        return;
    }
    if (g_batch_open) gpu_flush_locked(false, false);
    bool async = async_gpu();
    if (!async) {  // the previous submit was waited for: all of it is free
        free_retired_images(UINT64_MAX);
        for (VkDescriptorPool p : g_descriptor_pools)
            if (p) p_vkResetDescriptorPool(g_device, p, 0);
        g_descriptor_pool_idx = 0;
        g_upload_used = 0;
    } else if (pipelined()) {  // what the retired submits were the last to use (they free nothing themselves)
        free_retired_images(frame_completed());
    }
    if (!begin(true)) return;
    draw_begin_submit();
    gpu_profile_begin(g_cb);
    zero_draws_begin_submit(g_cb);
    // Pipelined: the part up to the last dispatch is queued as soon as it is recorded (nvn_frames.cpp). Not with the
    // profile or the zero-draw queries: they span the submit, which is then waited for whole.
    size_t split_after = gpu_profile_on() || zero_draws_on() ? SIZE_MAX : frame_plan_split(lists);
    uint64_t t0 = plat::monotonic_ns();
    const FrameTimes f0 = frame_times();
    for (size_t k = 0; k < lists.size(); k++) {
        replay_list(g_cb, st, *lists[k], 0);
        // After the last list with a dispatch, unless nothing follows it (replay_list may have split inside a list).
        g_cb = k == split_after && k + 1 < lists.size() ? frame_split(g_cb) : frame_cb(g_cb);
    }
    draw_end_rendering(g_cb);
    const FrameTimes f1 = frame_times();  // the first part's submit and ring waits are not replay time
    g_timing.submits++;
    g_timing.replay_ns += plat::monotonic_ns() - t0 - (f1.encode_ns - f0.encode_ns) - (f1.fence_ns - f0.fence_ns);
    g_timing.upload_bytes += async ? frame_upload_used() : g_upload_used;
    gpu_profile_mark(g_cb, "end");
    const bool has_copy_readbacks = copy_has_readbacks();
    if (async)  // the profile, zero-draw queries and snapshots read this submit's results right below: waited for
        frame_submit(VK_NULL_HANDLE, VK_NULL_HANDLE, draw_take_write_backs(),
                     gpu_profile_on() || zero_draws_on() || debug_snapshots_pending() || has_copy_readbacks);
    else
        end_and_wait(VK_NULL_HANDLE, VK_NULL_HANDLE);
    if (has_copy_readbacks) copy_apply_readbacks();
    draw_end_submit();  // not waited for: snapshots only (the write-backs went with the submit)
    gpu_profile_collect(), zero_draws_collect();
    debug_dump_requested(draw_take_dump_request());  // reads back in a submit of its own, which it waits for
    const FrameTimes f2 = frame_times();
    g_timing.encode_ns += f2.encode_ns - f_in.encode_ns, g_timing.fence_ns += f2.fence_ns - f_in.fence_ns;
    g_timing.submit_ns += plat::monotonic_ns() - t_in;
}

// Headless: the presented texture is only counted, logged and dumped (no swapchain). Nothing is submitted unless a
// frame dump is due: the empty submit was a Metal command buffer and a fence wait per frame.
uint64_t present_headless(uint64_t texture) {
    GpuImage* src = image_of(texture);  // made here if new, as before (the targets rendered into it share it, #44)
    static uint64_t presents = 0;
    presents++;
    if (std::getenv("NX_DRAW_STATS") && presents % (presents < 300 ? 60 : 300) == 0) draw_log_stats();
    if (presents % 60 == 0) log_timing(60), gpu_profile_log(60);
    if (std::getenv("NX_DRAW_STATS") && presents % 300 == 0) zero_draws_log();
    if (frame_dump_due(presents)) {
        if (src && src->layout != VK_IMAGE_LAYOUT_UNDEFINED && begin()) {
            GpuImage* shown = src;  // NX_PRESENT_TEST: what the present pass would put on a display (nvn_present.cpp)
            if (GpuImage* test = present_pass_test_target(); test && present_pass_record(g_cb, *src, nullptr, 0))
                test->layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, shown = test;
            transition(g_cb, *shown, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            bool dump = frame_dump_record(g_cb, *shown);
            if (async_gpu())
                frame_submit(VK_NULL_HANDLE, VK_NULL_HANDLE, {}, dump);  // a dumped frame is waited for
            else
                end_and_wait(VK_NULL_HANDLE, VK_NULL_HANDLE);
            if (dump) frame_dump_write(*shown, presents);
        }
        debug_dump_textures(presents);
    }
    return pace_present_now();
}

// The startup shader preparation (nvn_shader_prepare.cpp, nvn_pipeline.cpp) runs inside the first gpu_submit or
// gpu_present, under the GPU lock, before the game has drawn anything. Its progress goes to the platform (the Win32
// window's painted screen when the ImGui overlay is off) and to the overlay's compile screen, which is presented here
// on its own: a cleared swapchain image with the overlay on top, at most 30 times a second.
static bool swapchain_size_mismatch() {
    uint32_t pw = 0, ph = 0;
    plat::window_size(pw, ph);
    if (!pw || !ph) return false;
    bool sideways = g_sc_transform & (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
    uint32_t ew = sideways ? g_sc_extent.height : g_sc_extent.width;
    uint32_t eh = sideways ? g_sc_extent.width : g_sc_extent.height;
    return pw != ew || ph != eh;
}

static bool swapchain_needs_remake(VkResult r) {
    if (r == VK_ERROR_OUT_OF_DATE_KHR) return true;
    if (r == VK_SUBOPTIMAL_KHR) {
        VkSurfaceCapabilitiesKHR caps{};
        p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_physical, g_surface, &caps);
        if (caps.currentExtent.width != g_sc_current.width || caps.currentExtent.height != g_sc_current.height ||
            (present_pass_wanted() && !present_pass_failed() && caps.currentTransform != g_sc_transform))
            return true;
    }
    return swapchain_size_mismatch();
}

// A frame of the overlay alone: a cleared swapchain image with the overlay on top (the compile screen, the launcher).
// The caller holds the GPU lock.
static void present_overlay_frame() {
    GpuPhaseScope phase("present_overlay");
    gpu_flush_locked(false, true);
    static const bool headless_present = std::getenv("NX_HEADLESS_PRESENT") != nullptr;
    if ((plat::headless() && !headless_present) || plat::window_minimized()) return;
    if ((!g_swapchain || swapchain_size_mismatch()) && !make_swapchain()) return;
    uint32_t index = 0;
    VkSemaphore acquired = async_gpu() ? frame_acquire_semaphore() : g_acquired;
    VkResult r = p_vkAcquireNextImageKHR(g_device, g_swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        make_swapchain();
        return;
    }
    if (!check(r, "vkAcquireNextImageKHR (compile screen)") || !begin()) return;
    GpuImage dst;
    dst.image = g_sc_images[index];
    dst.format = g_sc_format;
    dst.width = g_sc_extent.width, dst.height = g_sc_extent.height;
    // HDR: the same colour and overlay through the HDR pass (nvn_hdr.cpp), at paper white like the game's frames.
    bool hdr = g_sc_hdr && hdr_source();
    if (hdr) {
        hdr_clear_source(g_cb, 0.035f, 0.024f, 0.07f);
        hdr = hdr_record(g_cb, index, false);
    }
    if (!hdr) {
        transition(g_cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue v{{0.035f, 0.024f, 0.07f, 1.0f}};
        VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        p_vkCmdClearColorImage(g_cb, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rr);
        transition(g_cb, dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        overlay::record(g_cb, index, g_sc_images, g_sc_format, g_sc_extent);
    }
    // NX_DUMP_PRESENTED with NX_DUMP_PREP=<n>: every nth compile-screen frame to frames/9NNNNN.ppm (tests)
    static const uint64_t dump_every = [] {
        const char* e = std::getenv("NX_DUMP_PREP");
        return e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    static uint64_t shown = 0;
    shown++;
    const bool dump = dump_every && dump_presented() && (g_sc_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
                      shown % dump_every == 0;
    if (dump) {
        dst.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        transition(g_cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        frame_dump_record(g_cb, dst);
        transition(g_cb, dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    VkSemaphore prev_rendered = VK_NULL_HANDLE;
    VkSemaphore rendered = frame_acquire_present_semaphore(index, &prev_rendered);
    if (async_gpu()) {
        frame_submit(acquired, rendered, {}, dump, prev_rendered);
        // Keep launcher/compile frames synchronous so ImGui buffer resizes cannot race in-flight GPU reads.
        frame_wait_all();
    } else {
        end_and_wait(acquired, rendered);
        frame_release_present_semaphore(prev_rendered);
    }
    if (dump) frame_dump_write(dst, 900000 + shown);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_swapchain;
    pi.pImageIndices = &index;
    r = p_vkQueuePresentKHR(g_queue, &pi);
    if (swapchain_needs_remake(r)) make_swapchain();
}

void prep_progress(uint64_t done, uint64_t total, bool visible, int kind) {
    plat::shader_compile_progress(done, total, visible);
    overlay::shader_progress(done, total, visible, kind);
    if (!visible || !overlay::enabled() || !g_device) return;
    static uint64_t last = 0;
    const uint64_t now = plat::monotonic_ns();
    if (last && now - last < 33'000'000ull) return;
    last = now;
    present_overlay_frame();
}

bool present_ui_frame() {
    std::lock_guard lk(g_gpu);
    drain_objects();
    if (!overlay::enabled() || !init()) return false;
    present_overlay_frame();
    return true;
}

bool precompile_shaders_now() {
    std::lock_guard lk(g_gpu);
    if (!init()) return false;
    return prepare_shader_catalog(true);
}

uint64_t gpu_vram_bytes() {
    if (!g_physical) return 0;
    if (const char* e = std::getenv("NX_VRAM_IMAGE_BUDGET_GB"); e && *e) {
        const double gb = std::atof(e);
        if (gb > 0.0) return uint64_t(gb * double(1ull << 30));
    }
    VkPhysicalDeviceMemoryProperties mp{};
    p_vkGetPhysicalDeviceMemoryProperties(g_physical, &mp);
    uint64_t total = 0;
    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i)
        if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) total += mp.memoryHeaps[i].size;
    return total;
}

bool gpu_is_integrated() {
    if (!g_physical) return false;
    VkPhysicalDeviceProperties props{};
    p_vkGetPhysicalDeviceProperties(g_physical, &props);
    return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
}

bool gpu_is_d3d12_wrapper() {
    return g_gpu_is_d3d12_wrapper.load(std::memory_order_relaxed);
}

bool g_fg_has_crop = false;
int32_t g_fg_crop[4] = {};

void present_framegen_mid() {
    std::lock_guard lk(g_gpu);
    GpuPhaseScope phase("framegen_mid");
    if (!frame_gen_ready() || !g_device || !g_swapchain || g_sc_hdr || plat::window_minimized() || plat::headless())
        return;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acq = VK_NULL_HANDLE, ren = VK_NULL_HANDLE;
    if (!frame_gen_begin_mid_cb(cb, fence, acq, ren)) return;

    uint32_t index = 0;
    VkResult r = p_vkAcquireNextImageKHR(g_device, g_swapchain, 100'000'000ull, acq, VK_NULL_HANDLE, &index);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        p_vkEndCommandBuffer(cb);
        return;
    }

    GpuImage* mid = frame_gen_interpolate(cb);
    if (!mid) {
        p_vkEndCommandBuffer(cb);
        return;
    }

    GpuImage dst;
    dst.image = g_sc_images[index];
    dst.format = g_sc_format;
    const int32_t* crop = g_fg_has_crop ? g_fg_crop : nullptr;
    const bool mid_upscaled = fsr_record(cb, *mid, dst, g_sc_extent, crop, false);
    if (!mid_upscaled) {
        transition(cb, *mid, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        transition(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit mblit{};
        mblit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        mblit.srcOffsets[1] = {int32_t(mid->width), int32_t(mid->height), 1};
        const uint32_t lw = mid->logical_width ? mid->logical_width : mid->width;
        const uint32_t lh = mid->logical_height ? mid->logical_height : mid->height;
        if (crop && crop[2] > 0 && crop[3] > 0 && crop[0] + crop[2] <= int32_t(lw) &&
            crop[1] + crop[3] <= int32_t(lh)) {
            const float sx = float(mid->width) / float(lw);
            const float sy = float(mid->height) / float(lh);
            mblit.srcOffsets[0] = {int32_t(std::lround(crop[0] * sx)), int32_t(std::lround(crop[1] * sy)), 0};
            mblit.srcOffsets[1] = {int32_t(std::lround((crop[0] + crop[2]) * sx)),
                                   int32_t(std::lround((crop[1] + crop[3]) * sy)), 1};
        }
        const float src_aspect = float(mblit.srcOffsets[1].x - mblit.srcOffsets[0].x) /
                                 std::max(1.0f, float(mblit.srcOffsets[1].y - mblit.srcOffsets[0].y));
        const float dst_aspect = float(g_sc_extent.width) / std::max(1.0f, float(g_sc_extent.height));
        int32_t dx0 = 0, dy0 = 0, dx1 = int32_t(g_sc_extent.width), dy1 = int32_t(g_sc_extent.height);
        if (std::fabs(src_aspect - dst_aspect) / dst_aspect > 0.02f) {
            VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
            VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            p_vkCmdClearColorImage(cb, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
            if (dst_aspect > src_aspect) {
                const int32_t fit_w = std::min(dx1, int32_t(std::lround(double(dy1) * src_aspect)));
                dx0 = (dx1 - fit_w) / 2;
                dx1 = dx0 + fit_w;
            } else {
                const int32_t fit_h = std::min(dy1, int32_t(std::lround(double(dx1) / src_aspect)));
                dy0 = (dy1 - fit_h) / 2;
                dy1 = dy0 + fit_h;
            }
        }
        mblit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        mblit.dstOffsets[0] = {dx0, dy0, 0};
        mblit.dstOffsets[1] = {dx1, dy1, 1};
        p_vkCmdBlitImage(cb, mid->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &mblit, VK_FILTER_LINEAR);
    }
    transition(cb, dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    overlay::record(cb, index, g_sc_images, g_sc_format, g_sc_extent);
    if (p_vkEndCommandBuffer(cb) != VK_SUCCESS) return;

    p_vkResetFences(g_device, 1, &fence);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acq;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &ren;
    if (p_vkQueueSubmit(g_queue, 1, &si, fence) != VK_SUCCESS) return;

    VkPresentInfoKHR mpi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    mpi.waitSemaphoreCount = 1;
    mpi.pWaitSemaphores = &ren;
    mpi.swapchainCount = 1;
    mpi.pSwapchains = &g_swapchain;
    mpi.pImageIndices = &index;
    p_vkQueuePresentKHR(g_queue, &mpi);
    plat::frame_presented();
}

bool spatial_aa_suppressed_by_temporal(const GpuImage& target) {
    return fsr_temporal_active() && !g_sc_hdr.load(std::memory_order_relaxed) && !present_pass_wanted() &&
           target.width <= g_sc_extent.width && target.height <= g_sc_extent.height &&
           (temporal_dlss_available() || temporal_fsr3_available());
}

void gpu_present(uint64_t texture, const int32_t* crop) {
    thread_local bool prio_set = false;
    if (!prio_set) plat::set_thread_high_priority(), prio_set = true;
    plat::perf_hint_thread();  // the thread that presents takes part in the frame (perf_hint.cpp)
    std::lock_guard lk(g_gpu);
    GpuPhaseScope phase("gpu_present");
    frame_gen_cancel_pending();
    button_icons_begin_frame();
    gpu_flush_locked(false, true);
    PresentTimer timer;
    drain_objects();  // under the GPU lock, as in gpu_submit
    if (!init()) return;
    if (!g_shader_prepare_checked) {
        g_shader_prepare_checked = true;
        prepare_shader_catalog();
        prepare_recorded_pipelines();
    }
    if (!async_gpu() || pipelined()) free_retired_images(async_gpu() ? frame_completed() : UINT64_MAX);
    if (plat::headless()) {
        timer.paced_ns += present_headless(texture);
        return;
    }
    if (plat::window_minimized()) {
        timer.paced_ns += pace_present_now();
        g_timing = {};
        return;
    }
    if (plat::window_generation() != g_window_gen) {  // Android: a new window after home or the lock screen
        if (async_gpu()) frame_wait_all();
        p_vkDeviceWaitIdle(g_device);
        frame_reset_present_semaphores();
        present_pass_release();
        overlay::release();
        hdr_release();
        fsr_release();
        fxaa_release();
        frame_gen_release();
        if (g_swapchain) p_vkDestroySwapchainKHR(g_device, g_swapchain, nullptr);
        g_swapchain = VK_NULL_HANDLE;
        log("nvn/vk: new window: surface and swapchain re-made");
        if (!make_surface()) return;
    }
    if (g_swapchain && (vsync_mode() != g_vsync_made ||
#ifdef _WIN32
                        (vsync_mode() == 1 && (frame_cap() >= 120 || frame_gen_active()) != g_high_cap_made) ||
#endif
                        false)) {  // the player changed VSync: a swapchain with the new mode
        if (async_gpu()) frame_wait_all();
        p_vkDeviceWaitIdle(g_device);
        frame_reset_present_semaphores();
        present_pass_release();
        overlay::release();
        hdr_release();
        fsr_release();
        fxaa_release();
        frame_gen_release();
        p_vkDestroySwapchainKHR(g_device, g_swapchain, nullptr);
        g_swapchain = VK_NULL_HANDLE;
        log("nvn/vk: VSync changed: swapchain re-made");
    }
    if (!g_swapchain && !make_swapchain()) return;
    uint32_t index = 0;
    VkSemaphore acquired = async_gpu() ? frame_acquire_semaphore() : g_acquired;
    VkResult r = p_vkAcquireNextImageKHR(g_device, g_swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        make_swapchain();
        return;
    }
    if (!check(r, "vkAcquireNextImageKHR") || !begin()) return;
    gpu_checkpoint(g_cb, "present_begin");
    GpuImage* src = image_of(texture);
    GpuImage swap_dst;
    swap_dst.image = g_sc_images[index];
    swap_dst.format = g_sc_format;
    // HDR: the blit writes into an RGBA16F image of the swapchain's size; the HDR pass (nvn_hdr.cpp) draws the overlay
    // on it and then puts it on the swapchain image with paper white and the highlights. FXAA and FSR 1 take only
    // 8-bit images (fxaa_record, fsr_record's source_view): with the RGBA16F window textures they step aside for the blit.
    GpuImage* hdr_dst = g_sc_hdr ? hdr_source() : nullptr;
    GpuImage& dst = hdr_dst ? *hdr_dst : swap_dst;
    if (src) {
        if (src->layout == VK_IMAGE_LAYOUT_UNDEFINED) {  // never rendered: pure black
            transition(g_cb, *src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue v{{0.0f, 0.0f, 0.0f, 1.0f}};
            VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            p_vkCmdClearColorImage(g_cb, src->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rr);
        }
    }
    // FXAA / SMAA 1x first when on (nvn_fxaa.cpp): normally runs pre-UI on the window target before 2D HUD/text draws.
    // Skip present-time spatial AA if pre-UI AA already ran for this frame, or when temporal upscaling/AA (FSR 3 / DLSS)
    // will process `src`, avoiding pre-blurred edges and an unnecessary compute pass.
    const bool pre_ui_aa_done = src && fxaa_consume_pre_ui(src->image);
    const bool skip_spatial_aa = pre_ui_aa_done || (src && spatial_aa_suppressed_by_temporal(*src));
    if (src && !skip_spatial_aa) gpu_checkpoint(g_cb, "present_fxaa");
    GpuImage* in = (src && !skip_spatial_aa) ? fxaa_record(g_cb, *src) : nullptr;
    if (!in) in = src;
    // 2x Async GPU Optical-Flow Frame Generation (Lossless-Scaling style 1-frame ring):
    // Capture real frame N into the 3-slot ring and present real frame N-1 immediately with zero sleep on the game
    // thread. The dedicated fg-presenter thread wakes exactly 8.33 ms later (when the GPU queue is idle) to compute
    // and present the interpolated Mid(N-1, N) frame directly onto the swapchain.
    if (frame_gen_active() && in && !hdr_dst) {
        in = frame_gen_capture(g_cb, *in);
        g_fg_has_crop = crop != nullptr;
        if (crop) std::memcpy(g_fg_crop, crop, sizeof g_fg_crop);
    }
    if (in) gpu_checkpoint(g_cb, "present_pass");
    bool drawn = in && (!fsr_active() || present_pass_wanted()) && !frame_gen_active() &&
                 present_pass_record(g_cb, *in, crop, index);  // nvn_present.cpp: leaves dst PRESENT_SRC

    if (in && !drawn) gpu_checkpoint(g_cb, "present_fsr");
    const bool upscaled = in && !drawn && fsr_record(g_cb, *in, dst, g_sc_extent, crop);
    // vkCmdBlitImage from an _SRGB window texture (e.g. NVN_FORMAT_RGBA8_SRGB) into a _UNORM swapchain decodes
    // sRGB->linear and writes linear values to a display that expects sRGB, crushing shadows/midtones (double gamma).
    // Also route downsampling (e.g. 4K/1440p internal resolution -> 1080p display) through the present pass so its
    // 4-tap (16-texel footprint) supersampling filter avoids single-tap bilinear aliasing on sharp edges.
    const bool srgb_to_unorm = in && !drawn && !upscaled && !hdr_dst &&
        (in->format == VK_FORMAT_R8G8B8A8_SRGB || in->format == VK_FORMAT_B8G8R8A8_SRGB) &&
        (g_sc_format == VK_FORMAT_R8G8B8A8_UNORM || g_sc_format == VK_FORMAT_B8G8R8A8_UNORM);
    const bool downsampling = in && !drawn && !upscaled && !hdr_dst &&
        (in->width > g_sc_extent.width || in->height > g_sc_extent.height);
    if (srgb_to_unorm || downsampling) {
        if (!present_pass_ready() && !present_pass_failed()) {
            if (present_pass_targets(g_sc_format, g_sc_images, g_sc_extent, g_sc_transform, true))
                log("nvn/vk: present pass active (%s: %ux%u format %d -> %ux%u format %d)",
                    downsampling ? "4-tap supersampling" : "UNORM-view sRGB", in->width, in->height,
                    int(in->format), g_sc_extent.width, g_sc_extent.height, int(g_sc_format));
        }
        gpu_checkpoint(g_cb, "present_pass");
        drawn = present_pass_record(g_cb, *in, crop, index);
    }
    if (in && !drawn && !upscaled) transition(g_cb, *in, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (!drawn) transition(g_cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (in && !drawn && !upscaled) {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(in->width), int32_t(in->height), 1};
        // nvnWindowSetCrop is in guest pixels; convert its rectangle to the upscaled Vulkan image.
        const uint32_t logical_width = in->logical_width ? in->logical_width : in->width;
        const uint32_t logical_height = in->logical_height ? in->logical_height : in->height;
        if (crop && crop[2] > 0 && crop[3] > 0 && crop[0] + crop[2] <= int32_t(logical_width) &&
            crop[1] + crop[3] <= int32_t(logical_height)) {
            const float scale_x = float(in->width) / float(logical_width);
            const float scale_y = float(in->height) / float(logical_height);
            const int32_t x0 = int32_t(std::lround(crop[0] * scale_x));
            const int32_t y0 = int32_t(std::lround(crop[1] * scale_y));
            const int32_t x1 = int32_t(std::lround((crop[0] + crop[2]) * scale_x));
            const int32_t y1 = int32_t(std::lround((crop[1] + crop[3]) * scale_y));
            blit.srcOffsets[0] = {x0, y0, 0}, blit.srcOffsets[1] = {x1, y1, 1};
        }
        const float src_aspect = float(blit.srcOffsets[1].x - blit.srcOffsets[0].x) /
                                 std::max(1.0f, float(blit.srcOffsets[1].y - blit.srcOffsets[0].y));
        const float dst_aspect = float(g_sc_extent.width) / std::max(1.0f, float(g_sc_extent.height));
        int32_t dx0 = 0, dy0 = 0, dx1 = int32_t(g_sc_extent.width), dy1 = int32_t(g_sc_extent.height);
        if (std::fabs(src_aspect - dst_aspect) / dst_aspect > 0.02f) {
            VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
            VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            p_vkCmdClearColorImage(g_cb, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
            if (dst_aspect > src_aspect) {
                const int32_t fit_w = std::min(dx1, int32_t(std::lround(double(dy1) * src_aspect)));
                dx0 = (dx1 - fit_w) / 2;
                dx1 = dx0 + fit_w;
            } else {
                const int32_t fit_h = std::min(dy1, int32_t(std::lround(double(dx1) / src_aspect)));
                dy0 = (dy1 - fit_h) / 2;
                dy1 = dy0 + fit_h;
            }
        }
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {dx0, dy0, 0};
        blit.dstOffsets[1] = {dx1, dy1, 1};
        gpu_checkpoint(g_cb, "present_blit");
        p_vkCmdBlitImage(g_cb, in->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    if (hdr_dst) {
        if (!in) hdr_clear_source(g_cb, 0.0f, 0.0f, 0.0f);  // nothing presented yet: black, not the last frame
        // Direct blit from an _SRGB window texture to RGBA16F hdr_source hardware-decodes sRGB -> linear.
        // FSR 1 / NIS / CAS / FSR 3 / DLSS and present-time FXAA/SMAA write sRGB-encoded values into R8G8B8A8_UNORM
        // g_out, so their blit to RGBA16F stays sRGB-encoded and hdr_present.frag decodes it when src_is_srgb == true.
        const bool src_is_srgb =
            in && (upscaled || in->format == VK_FORMAT_R8G8B8A8_UNORM || in->format == VK_FORMAT_B8G8R8A8_UNORM);
        if (!hdr_record(g_cb, index, src_is_srgb)) transition(g_cb, swap_dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);  // with the overlay
    } else {
        if (!drawn) transition(g_cb, dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        gpu_checkpoint(g_cb, "present_overlay");
        overlay::record(g_cb, index, g_sc_images, g_sc_format, g_sc_extent);  // the F1 menu and metrics (overlay/)
    }
    static uint64_t presents = 0;
    presents++;
    static const bool draw_stats = std::getenv("NX_DRAW_STATS") != nullptr;
    static const bool dump_fsr = std::getenv("NX_DUMP_FSR") != nullptr;
    if (draw_stats && presents % (presents < 300 ? 60 : 300) == 0) draw_log_stats();
    if (presents % 60 == 0) log_timing(60), gpu_profile_log(60);
    if (draw_stats && presents % 300 == 0) zero_draws_log();
    frame_sig_flush(presents);
    const bool due = frame_dump_due(presents);
    const bool want_shot = take_screenshot_request();
    GpuImage* shown = src;  // NX_DUMP_FSR: the image as presented (after FXAA and FSR 1)
    if (dump_fsr) shown = upscaled && fsr_output() ? fsr_output() : in;
    // NX_DUMP_PRESENTED: the swapchain image as it goes to the display (after the overlay), back to PRESENT_SRC after
    // the copy. Needs the TRANSFER_SRC usage make_swapchain asked for.
    GpuImage presented = swap_dst;
    if (!want_shot && dump_presented() && (g_sc_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        presented.width = g_sc_extent.width, presented.height = g_sc_extent.height;
        presented.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        shown = &presented;
    }
    bool dump = shown && (due || want_shot);
    if (dump) transition(g_cb, *shown, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);  // the present pass left it sampled
    dump = dump && frame_dump_record(g_cb, *shown);
    if (shown == &presented && due && !want_shot) transition(g_cb, presented, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    VkSemaphore prev_rendered = VK_NULL_HANDLE;
    VkSemaphore rendered = frame_acquire_present_semaphore(index, &prev_rendered);
    gpu_checkpoint(g_cb, "present_end");
    if (async_gpu())  // the blit's fence is not waited for (vkQueuePresentKHR waits on `rendered`); a dumped frame is
        frame_submit(acquired, rendered, {}, dump, prev_rendered);
    else {
        end_and_wait(acquired, rendered);
        frame_release_present_semaphore(prev_rendered);
    }
    if (dump && due) frame_dump_write(*shown, presents);
    if (dump && want_shot) screenshot_write_png(*shown);
    if (due) debug_dump_textures(presents);
    timer.paced_ns += pace_present_now();
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_swapchain;
    pi.pImageIndices = &index;
    r = p_vkQueuePresentKHR(g_queue, &pi);
    if (r == VK_ERROR_DEVICE_LOST) gpu_hung("vkQueuePresentKHR");
    plat::frame_presented();  // cores, CPU time, present intervals (frame_stats.cpp)
    if (frame_gen_ready() && !hdr_dst && !swapchain_needs_remake(r)) {
        frame_gen_schedule_mid(plat::monotonic_ns() + 8'333'333ull, present_framegen_mid);
    }
    // SUBOPTIMAL re-makes the swapchain only when the surface size changed: Android returns it for every present when
    // the swapchain's transform is not the display's (a Galaxy S23 did for Hades), a rebuild per frame.
    if (swapchain_needs_remake(r)) make_swapchain();
}

}  // namespace nx::nvn
