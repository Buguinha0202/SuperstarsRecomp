// 2x GPU Optical-Flow Frame Generation (60 FPS -> 120 FPS) for SuperstarsRecomp.
// Keeps a GPU copy of the previous presented frame (`g_prev`) and synthesizes an intermediate
// frame (`g_mid`) via runtime/shaders/framegen.comp. NX_FRAME_GEN=0|1 overrides the F1 setting.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include "nvn_vk.h"

namespace nx::nvn {

using namespace nx::vk;

namespace {

const uint32_t kFrameGenSpv[] = {
#include "framegen.comp.inc"
};

std::atomic<bool> g_enabled{false};
VkDescriptorSetLayout g_set_layout = VK_NULL_HANDLE;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkPipeline g_pipe = VK_NULL_HANDLE;
VkSampler g_sampler = VK_NULL_HANDLE;
VkDescriptorPool g_pool = VK_NULL_HANDLE;
constexpr uint32_t kRing = 16;
VkDescriptorSet g_sets[kRing] = {};
uint32_t g_next = 0;
GpuImage g_prev;
GpuImage g_mid;
std::unordered_map<VkImage, VkImageView> g_unorm_views;
bool g_has_prev = false;
bool g_failed = false;

// Sample sRGB window textures through a _UNORM alias view (like nvn_fsr.cpp) so prev and curr
// stay in the exact same sRGB byte space without hardware gamma decode flickering.
VkImageView unorm_source_view(const GpuImage& src) {
    if (src.format != VK_FORMAT_R8G8B8A8_SRGB && src.format != VK_FORMAT_B8G8R8A8_SRGB) return src.view;
    if (!src.mutable_format) return src.view;
    auto& v = g_unorm_views[src.image];
    if (!v) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = src.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = (src.format == VK_FORMAT_R8G8B8A8_SRGB) ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (p_vkCreateImageView(vk_device(), &vi, nullptr, &v) != VK_SUCCESS) v = VK_NULL_HANDLE;
    }
    return v ? v : src.view;
}

int forced_mode() {
    static const int f = [] {
        if (const char* e = std::getenv("NX_FRAME_GEN"); e && *e)
            return e[0] == '0' ? 0 : 1;
        return -1;
    }();
    return f;
}

bool init() {
    if (g_pipe) return true;
    if (g_failed) return false;
    VkDevice d = vk_device();
    VkDescriptorSetLayoutBinding b[3]{};
    b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    b[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    b[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 3;
    li.pBindings = b;

    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g_set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;

    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

    VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kRing * 2},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kRing},
    };
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = kRing;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = sizes;

    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof(kFrameGenSpv);
    mi.pCode = kFrameGenSpv;
    VkShaderModule mod = VK_NULL_HANDLE;

    bool ok = p_vkCreateDescriptorSetLayout(d, &li, nullptr, &g_set_layout) == VK_SUCCESS &&
              p_vkCreatePipelineLayout(d, &pl, nullptr, &g_layout) == VK_SUCCESS &&
              p_vkCreateSampler(d, &si, nullptr, &g_sampler) == VK_SUCCESS &&
              p_vkCreateDescriptorPool(d, &pi, nullptr, &g_pool) == VK_SUCCESS &&
              p_vkCreateShaderModule(d, &mi, nullptr, &mod) == VK_SUCCESS;
    if (ok) {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = mod;
        ci.stage.pName = "main";
        ci.layout = g_layout;
        ok = p_vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, &g_pipe) == VK_SUCCESS;
    }
    if (mod) p_vkDestroyShaderModule(d, mod, nullptr);
    if (ok) {
        VkDescriptorSetLayout layouts[kRing];
        for (auto& l : layouts) l = g_set_layout;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_pool;
        ai.descriptorSetCount = kRing;
        ai.pSetLayouts = layouts;
        ok = p_vkAllocateDescriptorSets(d, &ai, g_sets) == VK_SUCCESS;
    }
    if (!ok) {
        g_failed = true;
        log("nvn/framegen: Vulkan compute pipeline init failed; disabled");
        return false;
    }
    log("nvn/framegen: 2x optical-flow frame generation initialized");
    return true;
}

void drop_img(GpuImage& im) {
    VkDevice d = vk_device();
    if (im.view) p_vkDestroyImageView(d, im.view, nullptr);
    if (im.image) p_vkDestroyImage(d, im.image, nullptr);
    if (im.memory) p_vkFreeMemory(d, im.memory, nullptr);
    im = GpuImage{};
}

bool ensure_image(GpuImage& img, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    if (img.image && img.width == w && img.height == h) return true;
    drop_img(img);
    VkDevice d = vk_device();
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = usage;
    if (p_vkCreateImage(d, &ci, nullptr, &img.image) != VK_SUCCESS) {
        g_failed = true;
        return false;
    }
    VkMemoryRequirements req{};
    p_vkGetImageMemoryRequirements(d, img.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (p_vkAllocateMemory(d, &ai, nullptr, &img.memory) != VK_SUCCESS) {
        drop_img(img);
        g_failed = true;
        return false;
    }
    p_vkBindImageMemory(d, img.image, img.memory, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (p_vkCreateImageView(d, &vi, nullptr, &img.view) != VK_SUCCESS) {
        drop_img(img);
        g_failed = true;
        return false;
    }
    img.format = ci.format;
    img.width = w;
    img.height = h;
    img.mutable_format = false;
    return true;
}

bool is_rgba8(VkFormat fmt) {
    return fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB ||
           fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
}

}  // namespace

void set_frame_gen(bool on) {
    const bool prev = g_enabled.exchange(on, std::memory_order_relaxed);
    if (prev != on) {
        g_has_prev = false;
        log("nvn/framegen: %s", on ? "enabled (2x 120 FPS)" : "disabled");
    }
}

bool frame_gen_active() {
    const int f = forced_mode();
    return f >= 0 ? (f != 0) : g_enabled.load(std::memory_order_relaxed);
}

GpuImage* frame_gen_interpolate(VkCommandBuffer cb, GpuImage& curr) {
    if (!frame_gen_active() || !is_rgba8(curr.format) || !curr.width || !curr.height) return nullptr;
    if (!init()) return nullptr;
    if (!g_has_prev || !g_prev.image || g_prev.width != curr.width || g_prev.height != curr.height) return nullptr;

    const VkImageUsageFlags mid_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!ensure_image(g_mid, curr.width, curr.height, mid_usage)) return nullptr;

    transition(cb, g_prev, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    transition(cb, curr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    transition(cb, g_mid, VK_IMAGE_LAYOUT_GENERAL);

    VkDescriptorSet set = g_sets[g_next++ % kRing];
    VkDescriptorImageInfo prev_ii{g_sampler, g_prev.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo curr_ii{g_sampler, unorm_source_view(curr), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo out_ii{VK_NULL_HANDLE, g_mid.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[3]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &prev_ii};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &curr_ii};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &out_ii};
    p_vkUpdateDescriptorSets(vk_device(), 3, writes, 0, nullptr);

    struct Push {
        uint32_t width, height;
        float alpha, scene_cut_thresh;
    } push{curr.width, curr.height, 0.5f, 0.18f};
    p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe);
    p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout, 0, 1, &set, 0, nullptr);
    p_vkCmdPushConstants(cb, g_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    p_vkCmdDispatch(cb, (curr.width + 15) / 16, (curr.height + 15) / 16, 1);

    g_mid.logical_width = curr.logical_width;
    g_mid.logical_height = curr.logical_height;
    return &g_mid;
}

void frame_gen_capture(VkCommandBuffer cb, GpuImage& curr) {
    if (!frame_gen_active() || !is_rgba8(curr.format) || !curr.width || !curr.height) {
        g_has_prev = false;
        return;
    }
    if (!init()) return;
    const VkImageUsageFlags prev_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!ensure_image(g_prev, curr.width, curr.height, prev_usage)) return;

    transition(cb, curr, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(cb, g_prev, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // Use raw vkCmdCopyImage for both R8G8B8A8_UNORM and R8G8B8A8_SRGB so sRGB bytes are copied 1:1 without gamma decode.
    if (curr.format == g_prev.format || curr.format == VK_FORMAT_R8G8B8A8_SRGB) {
        VkImageCopy copy{};
        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {curr.width, curr.height, 1};
        p_vkCmdCopyImage(cb, curr.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         g_prev.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(curr.width), int32_t(curr.height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {int32_t(g_prev.width), int32_t(g_prev.height), 1};
        p_vkCmdBlitImage(cb, curr.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         g_prev.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    }
    g_has_prev = true;
}

void frame_gen_release() {
    g_has_prev = false;
    VkDevice d = vk_device();
    for (auto& kv : g_unorm_views) {
        if (kv.second) p_vkDestroyImageView(d, kv.second, nullptr);
    }
    g_unorm_views.clear();
    drop_img(g_prev);
    drop_img(g_mid);
}

}  // namespace nx::nvn
