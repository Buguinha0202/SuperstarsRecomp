// NVN copies between textures (docs/NVN.md, N6). nvnCommandBufferCopyTextureToTexture(cmd, const NVNtexture* src,
// const NVNtextureView* srcView, const NVNcopyRegion* srcRegion, const NVNtexture* dst, const NVNtextureView* dstView,
// const NVNcopyRegion* dstRegion, int copyFlags) (Wonder's call sites). NVNcopyRegion {int x, y, z, width, height,
// depth}; for array textures z/depth are layers. Flags: 1 linear filter, 4/8/16 mirror x/y/z (2 selects the 2D
// engine: no difference here). Replayed as a vkCmdCopyImage when formats and sizes match, else a vkCmdBlitImage.
// Wonder copies its frame into a texture for screen transitions (the opening's cloud wipe).
// Copies within one image (another level or layer, or another rectangle of the same one: blur chains, mips, atlases;
// textures over one storage share an image since #36) are replayed with the image in GENERAL, as Vulkan allows when
// the regions do not overlap; overlapping ones are dropped (G10). NX_COPY_NO_SAME_IMAGE=1: all dropped, the old way.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

#include <nx/game.h>

#include "nvn_astc.h"
#include "nvn_pipeline.h"
#include "nvn_vk.h"
#include "nvn_ultrawide.h"

namespace nx::nvn {

using namespace vk;

namespace {

struct CopyInfo {
    ViewInfo src_view, dst_view;
    int32_t src[6] = {}, dst[6] = {};
    uint32_t flags = 0;
};

void CopyTextureToTexture(CPU& c) {
    CopyInfo info;
    info.src_view = read_view(c, c.x[2]);
    info.dst_view = read_view(c, c.x[5]);
    for (int k = 0; k < 6; k++) {
        info.src[k] = c.x[3] ? ld<int32_t>(c.x[3] + 4ull * k) : 0;
        info.dst[k] = c.x[6] ? ld<int32_t>(c.x[6] + 4ull * k) : 0;
    }
    info.flags = uint32_t(c.x[7]);
    Cmd cmd{Cmd::CopyTextureToTexture};
    cmd.a[0] = c.x[1], cmd.a[1] = c.x[4];
    record(c.x[0], cmd, &info, sizeof info);
}

bool compressed(VkFormat f) {
    return (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

// A copy within one image keeps it GENERAL, where transition() records nothing: the writes before it (a pass,
// another copy) and the reads after it need a barrier of their own.
void general_barrier(VkCommandBuffer cb, const GpuImage& img) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &b);
}

// Half-open ranges [a0, a0 + an) and [b0, b0 + bn) intersect.
bool ranges_meet(int64_t a0, int64_t an, int64_t b0, int64_t bn) { return a0 < b0 + bn && b0 < a0 + an; }

bool vk_host_format_block(VkFormat f, uint32_t& bw, uint32_t& bh, uint32_t& bpb) {
    if (uint32_t b = vk_block_bytes(f)) {
        bw = bh = 1, bpb = b;
        return true;
    }
    switch (f) {
        case VK_FORMAT_D32_SFLOAT_S8_UINT: bw = 1, bh = 1, bpb = 4; return true;  // depth aspect only
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        case VK_FORMAT_BC4_UNORM_BLOCK: case VK_FORMAT_BC4_SNORM_BLOCK:
            bw = 4, bh = 4, bpb = 8; return true;
        case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK:
        case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC5_UNORM_BLOCK: case VK_FORMAT_BC5_SNORM_BLOCK:
        case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK:
        case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK:
            bw = 4, bh = 4, bpb = 16; return true;
        case VK_FORMAT_ASTC_4x4_UNORM_BLOCK: case VK_FORMAT_ASTC_4x4_SRGB_BLOCK:
            bw = 4, bh = 4, bpb = 16; return true;
        case VK_FORMAT_ASTC_5x4_UNORM_BLOCK: case VK_FORMAT_ASTC_5x4_SRGB_BLOCK:
            bw = 5, bh = 4, bpb = 16; return true;
        case VK_FORMAT_ASTC_5x5_UNORM_BLOCK: case VK_FORMAT_ASTC_5x5_SRGB_BLOCK:
            bw = 5, bh = 5, bpb = 16; return true;
        case VK_FORMAT_ASTC_6x5_UNORM_BLOCK: case VK_FORMAT_ASTC_6x5_SRGB_BLOCK:
            bw = 6, bh = 5, bpb = 16; return true;
        case VK_FORMAT_ASTC_6x6_UNORM_BLOCK: case VK_FORMAT_ASTC_6x6_SRGB_BLOCK:
            bw = 6, bh = 6, bpb = 16; return true;
        case VK_FORMAT_ASTC_8x5_UNORM_BLOCK: case VK_FORMAT_ASTC_8x5_SRGB_BLOCK:
            bw = 8, bh = 5, bpb = 16; return true;
        case VK_FORMAT_ASTC_8x6_UNORM_BLOCK: case VK_FORMAT_ASTC_8x6_SRGB_BLOCK:
            bw = 8, bh = 6, bpb = 16; return true;
        case VK_FORMAT_ASTC_8x8_UNORM_BLOCK: case VK_FORMAT_ASTC_8x8_SRGB_BLOCK:
            bw = 8, bh = 8, bpb = 16; return true;
        case VK_FORMAT_ASTC_10x5_UNORM_BLOCK: case VK_FORMAT_ASTC_10x5_SRGB_BLOCK:
            bw = 10, bh = 5, bpb = 16; return true;
        case VK_FORMAT_ASTC_10x6_UNORM_BLOCK: case VK_FORMAT_ASTC_10x6_SRGB_BLOCK:
            bw = 10, bh = 6, bpb = 16; return true;
        case VK_FORMAT_ASTC_10x8_UNORM_BLOCK: case VK_FORMAT_ASTC_10x8_SRGB_BLOCK:
            bw = 10, bh = 8, bpb = 16; return true;
        case VK_FORMAT_ASTC_10x10_UNORM_BLOCK: case VK_FORMAT_ASTC_10x10_SRGB_BLOCK:
            bw = 10, bh = 10, bpb = 16; return true;
        case VK_FORMAT_ASTC_12x10_UNORM_BLOCK: case VK_FORMAT_ASTC_12x10_SRGB_BLOCK:
            bw = 12, bh = 10, bpb = 16; return true;
        case VK_FORMAT_ASTC_12x12_UNORM_BLOCK: case VK_FORMAT_ASTC_12x12_SRGB_BLOCK:
            bw = 12, bh = 12, bpb = 16; return true;
        default: bw = 1, bh = 1, bpb = 0; return false;
    }
}

void widen_r11g11b10_copy(const uint8_t* src, uint8_t* dst, uint64_t texels) {
    for (uint64_t k = 0; k < texels; ++k) {
        uint32_t v;
        std::memcpy(&v, src + k * 4, 4);
        uint16_t h[4] = {uint16_t((v & 0x7FF) << 4), uint16_t(((v >> 11) & 0x7FF) << 4),
                         uint16_t(((v >> 22) & 0x3FF) << 5), 0x3C00};
        std::memcpy(dst + k * 8, h, 8);
    }
}

uint64_t g_same_image = 0, g_same_overlap = 0;

struct CopyReadback {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;
    uint8_t* dst_base = nullptr;
    uint64_t dst_storage_size = 0;
    uint64_t dst_stride = 0;
    uint64_t dst_slice_stride = 0;
    uint64_t dx_bytes = 0;
    uint64_t tight_row = 0;
    uint32_t dy = 0;
    uint32_t rows = 0;
    uint32_t base_layer = 0;
    uint32_t layers = 0;
};
std::vector<CopyReadback> g_copy_readbacks;

// Copies a pitch-linear GPU destination texture region into a host-visible readback buffer so CPU
// readers (e.g. Eatsa Pizza's NdRender::TextureCopyRequest -> NdTexture::TgaEncode) see GPU output.
void queue_linear_readback(VkCommandBuffer cb, const GpuImage& src, const Texture& dst_tex, GpuImage& dst,
                           const VkImageSubresourceLayers& ds, int32_t dx, int32_t dy, int32_t dz,
                           int32_t dw, int32_t dh, uint32_t dd, bool d3d) {
    if (!dst_tex.stride || !dst_tex.memory || !dst_tex.storage_size || compressed(dst.format) ||
        dst.aspect != VK_IMAGE_ASPECT_COLOR_BIT || dst.render_scale != 1.0f || dst.uw || ds.mipLevel != 0 ||
        dx < 0 || dy < 0 || dz < 0 || dw <= 0 || dh <= 0)
        return;
    uint32_t bw = 1, bh = 1, nvn_bpb = 0;
    format_block(dst_tex.format, bw, bh, nvn_bpb);
    const uint32_t bpp = vk_block_bytes(dst.format);
    if (!bpp || bw != 1 || bh != 1 || bpp != nvn_bpb) return;
    const uint32_t slices = d3d ? std::max(1u, dd) : ds.layerCount;
    const uint64_t tight_row = uint64_t(dw) * bpp;
    const uint64_t total_bytes = tight_row * uint64_t(dh) * slices;
    if (!total_bytes || total_bytes > (64ull << 20) || dst_tex.stride < tight_row) return;

    VkDevice d = vk_device();
    CopyReadback rb;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = total_bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (p_vkCreateBuffer(d, &bi, nullptr, &rb.buffer) != VK_SUCCESS) return;
    VkMemoryRequirements req{};
    p_vkGetBufferMemoryRequirements(d, rb.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex =
        memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* ptr = nullptr;
    if (p_vkAllocateMemory(d, &ai, nullptr, &rb.memory) != VK_SUCCESS ||
        p_vkBindBufferMemory(d, rb.buffer, rb.memory, 0) != VK_SUCCESS ||
        p_vkMapMemory(d, rb.memory, 0, VK_WHOLE_SIZE, 0, &ptr) != VK_SUCCESS || !ptr) {
        if (rb.buffer) p_vkDestroyBuffer(d, rb.buffer, nullptr);
        if (rb.memory) p_vkFreeMemory(d, rb.memory, nullptr);
        return;
    }

    rb.mapped = static_cast<uint8_t*>(ptr);
    rb.dst_base = reinterpret_cast<uint8_t*>(dst_tex.memory);
    rb.dst_storage_size = dst_tex.storage_size;
    rb.dst_stride = dst_tex.stride;
    rb.dst_slice_stride = uint64_t(dst_tex.stride) * dst.height;
    rb.dx_bytes = uint64_t(dx) * bpp;
    rb.tight_row = tight_row;
    rb.dy = uint32_t(dy);
    rb.rows = uint32_t(dh);
    rb.base_layer = d3d ? uint32_t(dz) : ds.baseArrayLayer;
    rb.layers = slices;

    transition(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy bic{};
    bic.bufferOffset = 0;
    bic.bufferRowLength = 0;
    bic.bufferImageHeight = 0;
    bic.imageSubresource = ds;
    bic.imageOffset = {dx, dy, d3d ? dz : 0};
    bic.imageExtent = {uint32_t(dw), uint32_t(dh), d3d ? slices : 1u};
    p_vkCmdCopyImageToBuffer(cb, dst.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &bic);
    transition(cb, dst, VK_IMAGE_LAYOUT_GENERAL);

    static int logged = 0;
    if (logged++ < 3)
        log("nvn: copy_tex linear readback %dx%d stride %u fmt %#x (vk %d) <- src %ux%u (vk %d rendered=%d) -> guest %llx",
            dw, dh, dst_tex.stride, dst_tex.format, int(dst.format), src.width, src.height, int(src.format),
            int(src.rendered), (unsigned long long)dst_tex.memory);
    g_copy_readbacks.push_back(rb);
}

}  // namespace

void replay_copy(VkCommandBuffer cb, const Cmd& c, const CmdList& list) {
    static const bool off = std::getenv("NX_NO_COPY") != nullptr;  // debug: skip texture copies
    if (off) return;
    if (c.blob >= list.blobs.size() || list.blobs[c.blob].size() != sizeof(CopyInfo)) return;
    CopyInfo info;
    std::memcpy(&info, list.blobs[c.blob].data(), sizeof info);
    GpuImage* src = ensure_contents(cb, c.a[0]);
    GpuImage* dst = ensure_contents(cb, c.a[1]);
    if (!src || !dst) return;
    bool same = src == dst;
    static const bool no_same = std::getenv("NX_COPY_NO_SAME_IMAGE") != nullptr;  // bisecting: the old way
    if (same && no_same) return;
    uint32_t sl = std::min(info.src_view.base_level, src->levels - 1), dl = std::min(info.dst_view.base_level, dst->levels - 1);
    bool s3d = src->view_type == VK_IMAGE_VIEW_TYPE_3D, d3d = dst->view_type == VK_IMAGE_VIEW_TYPE_3D;
    auto sub = [](const GpuImage& img, uint32_t level, int32_t z, int32_t depth, uint32_t view_layer, bool is3d) {
        VkImageAspectFlags aspect = img.aspect;
        uint32_t layer = is3d ? 0 : std::min<uint32_t>(uint32_t(std::max(z, 0)) + view_layer, img.layers - 1);
        uint32_t count = is3d ? 1 : std::clamp<uint32_t>(uint32_t(std::max(depth, 1)), 1, img.layers - layer);
        return VkImageSubresourceLayers{aspect, level, layer, count};
    };
    VkImageSubresourceLayers ss = sub(*src, sl, info.src[2], info.src[5], info.src_view.min_layer, s3d);
    VkImageSubresourceLayers ds = sub(*dst, dl, info.dst[2], info.dst[5], info.dst_view.min_layer, d3d);
    auto scaled_origin = [](int32_t value, float scale) { return int32_t(std::lround(value * scale)); };
    auto scaled_extent = [&](int32_t origin, int32_t extent, float scale) {
        int32_t a = scaled_origin(origin, scale);
        int32_t b = scaled_origin(origin + extent, scale);
        return std::max(1, b - a);
    };
    const uint32_t src_mip_w = std::max(1u, src->width >> sl);
    const uint32_t src_mip_h = std::max(1u, src->height >> sl);
    const uint32_t dst_mip_w = std::max(1u, dst->width >> dl);
    const uint32_t dst_mip_h = std::max(1u, dst->height >> dl);
    const float sx_scale = src->uw ? (float(src->width) / float(std::max(1u, src->logical_width))) : src->render_scale;
    const float dx_scale = dst->uw ? (float(dst->width) / float(std::max(1u, dst->logical_width))) : dst->render_scale;
    int32_t sx = scaled_origin(info.src[0], sx_scale), sy = scaled_origin(info.src[1], src->render_scale);
    int32_t dx = scaled_origin(info.dst[0], dx_scale), dy = scaled_origin(info.dst[1], dst->render_scale);
    int32_t sw = scaled_extent(info.src[0], std::max(info.src[3], 1), sx_scale);
    int32_t sh = scaled_extent(info.src[1], std::max(info.src[4], 1), src->render_scale);
    int32_t dw = scaled_extent(info.dst[0], std::max(info.dst[3], 1), dx_scale);
    int32_t dh = scaled_extent(info.dst[1], std::max(info.dst[4], 1), dst->render_scale);
    sx = std::clamp(sx, 0, int32_t(src_mip_w));
    sy = std::clamp(sy, 0, int32_t(src_mip_h));
    sw = std::min(sw, int32_t(src_mip_w) - sx);
    sh = std::min(sh, int32_t(src_mip_h) - sy);
    dx = std::clamp(dx, 0, int32_t(dst_mip_w));
    dy = std::clamp(dy, 0, int32_t(dst_mip_h));
    dw = std::min(dw, int32_t(dst_mip_w) - dx);
    dh = std::min(dh, int32_t(dst_mip_h) - dy);
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    if (same) {
        // One subresource and layer range, and the rectangles (and 3D slices) meet: Vulkan forbids it, dropped.
        bool overlap = ss.mipLevel == ds.mipLevel &&
                       ranges_meet(ss.baseArrayLayer, ss.layerCount, ds.baseArrayLayer, ds.layerCount) &&
                       ranges_meet(sx, sw, dx, dw) && ranges_meet(sy, sh, dy, dh) &&
                       (!s3d || ranges_meet(info.src[2], std::max(info.src[5], 1), info.dst[2],
                                            std::max(info.dst[5], 1)));
        g_same_image++, g_same_overlap += overlap;
        if (g_same_image == 1 || g_same_image % 1000 == 0 || (overlap && g_same_overlap <= 5))
            log("nvn: %llu copies within one image (%llu overlapping, dropped); this one %llx level %u -> %u, "
                "layer %u -> %u%s",
                (unsigned long long)g_same_image, (unsigned long long)g_same_overlap, (unsigned long long)c.a[0],
                ss.mipLevel, ds.mipLevel, ss.baseArrayLayer, ds.baseArrayLayer, overlap ? " (overlapping)" : "");
        if (overlap) return;
    }
    static const bool trace_cubes = std::getenv("NX_TRACE_CUBES") != nullptr;
    static int cube_logs = 0;
    if (trace_cubes && (dst->view_type == VK_IMAGE_VIEW_TYPE_CUBE || dst->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
        cube_logs++ < 400)
        log("cubes: copy %llx -> %llx level %u layer %u+%u (z %d depth %d view layer %u) %dx%d", (unsigned long long)c.a[0],
            (unsigned long long)c.a[1], ds.mipLevel, ds.baseArrayLayer, ds.layerCount, info.dst[2], info.dst[5],
            info.dst_view.min_layer, info.dst[3], info.dst[4]);
    VkImageLayout sly = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageLayout dly = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    transition(cb, *src, sly);
    transition(cb, *dst, dly);
    if (same) general_barrier(cb, *src);
    bool mirror = info.flags & (4 | 8 | 16);
    if (src->format == dst->format && sw == dw && sh == dh && !mirror && ss.layerCount == ds.layerCount) {
        VkImageCopy r{};
        r.srcSubresource = ss, r.dstSubresource = ds;
        r.srcOffset = {sx, sy, s3d ? info.src[2] : 0};
        r.dstOffset = {dx, dy, d3d ? info.dst[2] : 0};
        r.extent = {uint32_t(sw), uint32_t(sh), s3d ? uint32_t(std::max(info.src[5], 1)) : 1u};
        if (gpu_checkpoints_on()) {
            char dim[20], fmt[20];
            std::snprintf(dim, sizeof dim, "%dx%d", sw, sh);
            std::snprintf(fmt, sizeof fmt, "f%d", int(dst->format));
            gpu_checkpoint(cb, "copy_img", dim, fmt);
        }
        p_vkCmdCopyImage(cb, src->image, sly, dst->image, dly, 1, &r);
    } else if (!compressed(src->format) && !compressed(dst->format) && src->aspect == dst->aspect) {
        VkImageBlit b{};
        b.srcSubresource = ss, b.dstSubresource = ds;
        ds.layerCount = ss.layerCount = std::min(ss.layerCount, ds.layerCount);
        b.srcSubresource.layerCount = b.dstSubresource.layerCount = ss.layerCount;
        b.srcOffsets[0] = {sx, sy, 0};
        b.srcOffsets[1] = {sx + sw, sy + sh, 1};
        b.dstOffsets[0] = {dx, dy, 0};
        b.dstOffsets[1] = {dx + dw, dy + dh, 1};
        if (info.flags & 4) std::swap(b.dstOffsets[0].x, b.dstOffsets[1].x);
        if (info.flags & 8) std::swap(b.dstOffsets[0].y, b.dstOffsets[1].y);
        bool linear = (info.flags & 1) && src->aspect == VK_IMAGE_ASPECT_COLOR_BIT;
        if (gpu_checkpoints_on()) {
            char sdim[20], ddim[20];
            std::snprintf(sdim, sizeof sdim, "%dx%d", sw, sh);
            std::snprintf(ddim, sizeof ddim, "%dx%d", dw, dh);
            gpu_checkpoint(cb, "blit_img", sdim, ddim);
        }
        p_vkCmdBlitImage(cb, src->image, sly, dst->image, dly, 1, &b, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    } else {
        static int logged = 0;
        if (logged++ < 5)
            log("nvn: copy %llx -> %llx not replayed (formats %d -> %d, %dx%d -> %dx%d)", (unsigned long long)c.a[0],
                (unsigned long long)c.a[1], int(src->format), int(dst->format), sw, sh, dw, dh);
        return;
    }
    if (same) general_barrier(cb, *dst);
    dst->rendered = true;  // GPU-written from now on
    if (Texture* dst_tex = get<Texture>(c.a[1])) {
        if (dst_tex->window && !same && src->rendered && (src->aspect & VK_IMAGE_ASPECT_COLOR_BIT) &&
            src->logical_width >= 1280 && src->logical_height >= 720 &&
            dw >= int32_t(dst->width) * 3 / 4 && dh >= int32_t(dst->height) * 3 / 4) {
            fxaa_note_window_scene(dst->image);
        }
        queue_linear_readback(cb, *src, *dst_tex, *dst, ds, dx, dy, info.dst[2], dw, dh,
                              uint32_t(std::max(info.dst[5], 1)), d3d);
    }
}

namespace {

struct ClearTexInfo {
    ViewInfo view;
    int32_t region[6] = {};
    uint32_t has_region = 0;
    uint32_t kind = 0;  // 0 float, 1 int, 2 uint
    uint32_t color_bits[4] = {};
};

template <uint32_t Kind>
void ClearTextureImpl(CPU& c) {
    uw_relax_mps_frustums();
    // (cmd, dstTexture, dstView, dstRegion, color, mask)
    ClearTexInfo info;
    info.view = read_view(c, c.x[2]);
    if (c.x[3]) {
        info.has_region = 1;
        for (int k = 0; k < 6; k++) info.region[k] = ld<int32_t>(c.x[3] + 4ull * k);
    }
    info.kind = Kind;
    if (c.x[4]) std::memcpy(info.color_bits, reinterpret_cast<const void*>(c.x[4]), 16);
    Cmd cmd{Cmd::ClearTexture};
    cmd.a[0] = c.x[1];
    cmd.mask = uint32_t(c.x[5]);
    if (Texture* tx = get<Texture>(cmd.a[0])) tx->render_target.store(true, std::memory_order_relaxed);
    record(c.x[0], cmd, &info, sizeof info);
}

struct CopyBufTexInfo {
    ViewInfo dst_view;
    int32_t dst[6] = {};
    uint32_t flags = 0;
};

void SetCopyRowStride(CPU& c) {
    Cmd cmd{Cmd::SetCopyRowStride};
    cmd.a[0] = c.x[1];
    record(c.x[0], cmd);
}

void SetCopyImageStride(CPU& c) {
    Cmd cmd{Cmd::SetCopyImageStride};
    cmd.a[0] = c.x[1];
    record(c.x[0], cmd);
}

void CopyBufferToTexture(CPU& c) {
    // (cmd, srcAddress, dstTexture, dstView, dstRegion, flags)
    CopyBufTexInfo info;
    info.dst_view = read_view(c, c.x[3]);
    for (int k = 0; k < 6; k++) info.dst[k] = c.x[4] ? ld<int32_t>(c.x[4] + 4ull * k) : 0;
    info.flags = uint32_t(c.x[5]);
    Cmd cmd{Cmd::CopyBufferToTexture};
    cmd.a[0] = c.x[1];
    cmd.a[1] = c.x[2];
    record(c.x[0], cmd, &info, sizeof info);
}

uint64_t g_copy_row_stride = 0;
uint64_t g_copy_image_stride = 0;

}  // namespace

void copy_set_row_stride(uint64_t stride) { g_copy_row_stride = stride; }
void copy_set_image_stride(uint64_t stride) { g_copy_image_stride = stride; }
bool copy_has_readbacks() { return !g_copy_readbacks.empty(); }

void copy_apply_readbacks() {
    if (g_copy_readbacks.empty()) return;
    VkDevice d = vk_device();
    for (CopyReadback& rb : g_copy_readbacks) {
        for (uint32_t s = 0; s < rb.layers; ++s) {
            for (uint32_t r = 0; r < rb.rows; ++r) {
                const uint64_t dst_off = uint64_t(rb.base_layer + s) * rb.dst_slice_stride +
                                         uint64_t(rb.dy + r) * rb.dst_stride + rb.dx_bytes;
                if (dst_off <= rb.dst_storage_size && rb.tight_row <= rb.dst_storage_size - dst_off) {
                    const uint64_t src_off = (uint64_t(s) * rb.rows + r) * rb.tight_row;
                    std::memcpy(rb.dst_base + dst_off, rb.mapped + src_off, size_t(rb.tight_row));
                }
            }
        }
        p_vkUnmapMemory(d, rb.memory);
        p_vkDestroyBuffer(d, rb.buffer, nullptr);
        p_vkFreeMemory(d, rb.memory, nullptr);
    }
    g_copy_readbacks.clear();
}

void replay_clear_texture(VkCommandBuffer cb, const Cmd& c, const CmdList& list) {
    if (c.blob >= list.blobs.size() || list.blobs[c.blob].size() != sizeof(ClearTexInfo)) return;
    ClearTexInfo info;
    std::memcpy(&info, list.blobs[c.blob].data(), sizeof info);
    if (!(c.mask & 0xF)) return;
    GpuImage* dst = info.has_region ? ensure_contents(cb, c.a[0]) : image_of(c.a[0]);
    if (!dst || dst->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;

    uint32_t base_level = std::min(info.view.base_level, dst->levels - 1);
    uint32_t level_count = info.view.levels ? std::min(info.view.levels, dst->levels - base_level)
                                            : (info.has_region ? 1u : dst->levels - base_level);
    bool is3d = dst->view_type == VK_IMAGE_VIEW_TYPE_3D;
    uint32_t base_layer = is3d ? 0u : std::min(info.view.min_layer + uint32_t(std::max(0, info.region[2])), dst->layers - 1);
    uint32_t layer_count = is3d ? 1u
                                : (info.has_region ? std::clamp<uint32_t>(uint32_t(std::max(1, info.region[5])), 1, dst->layers - base_layer)
                                                   : (info.view.layers ? std::min(info.view.layers, dst->layers - base_layer)
                                                                       : dst->layers - base_layer));
    uint32_t lw = std::max(1u, dst->width >> base_level);
    uint32_t lh = std::max(1u, dst->height >> base_level);
    const float sx_scale = dst->uw ? (float(dst->width) / float(std::max(1u, dst->logical_width))) : dst->render_scale;
    int32_t rx = info.has_region ? int32_t(std::lround(info.region[0] * sx_scale)) : 0;
    int32_t ry = info.has_region ? int32_t(std::lround(info.region[1] * dst->render_scale)) : 0;
    uint32_t rw = info.has_region ? uint32_t(std::max(1, int32_t(std::lround((info.region[0] + info.region[3]) * sx_scale)) - rx)) : lw;
    uint32_t rh = info.has_region ? uint32_t(std::max(1, int32_t(std::lround((info.region[1] + info.region[4]) * dst->render_scale)) - ry)) : lh;
    rx = std::clamp(rx, 0, int32_t(lw));
    ry = std::clamp(ry, 0, int32_t(lh));
    rw = std::min(rw, lw - uint32_t(rx));
    rh = std::min(rh, lh - uint32_t(ry));
    if (!rw || !rh) return;

    bool whole = rx == 0 && ry == 0 && rw >= lw && rh >= lh;
    bool all_channels = (c.mask & 0xF) == 0xF;
    VkClearColorValue cv{};
    std::memcpy(&cv, info.color_bits, 16);
    static const bool mps_game = nx::game::kInfo.id && std::strcmp(nx::game::kInfo.id, "mps") == 0;
    if (mps_game && uw_on() && dst->uw && info.kind == 0) {
        const float r = cv.float32[0], g = cv.float32[1], b = cv.float32[2];
        const Texture* tex = get<Texture>(c.a[0]);
        const bool nd_default_grey =
            std::fabs(r - 0.25f) < 0.01f && std::fabs(g - 0.25f) < 0.01f && std::fabs(b - 0.25f) < 0.01f;
        const bool final_target =
            tex && (tex->window || dst->format == VK_FORMAT_R8G8B8A8_SRGB || dst->format == VK_FORMAT_B8G8R8A8_SRGB);
        const bool neutral_grey = std::fabs(r - g) < 0.02f && std::fabs(g - b) < 0.02f && r > 0.005f && r < 0.75f;
        if (nd_default_grey || (final_target && neutral_grey)) {
            static std::set<std::string> seen_clear_tex;
            if (seen_clear_tex.size() < 5) {
                char desc[128];
                std::snprintf(desc, sizeof desc, "%ux%u:f%d:w%u:%.3f,%.3f,%.3f", dst->logical_width,
                              dst->logical_height, int(dst->format), unsigned(tex && tex->window), r, g, b);
                if (seen_clear_tex.insert(desc).second)
                    log("nvn: uw clear_texture grey->black %ux%u fmt=%d win=%u (%.3f,%.3f,%.3f)",
                        dst->logical_width, dst->logical_height, int(dst->format), unsigned(tex && tex->window),
                        r, g, b);
            }
            cv.float32[0] = 0.0f;
            cv.float32[1] = 0.0f;
            cv.float32[2] = 0.0f;
            std::memcpy(info.color_bits, cv.float32, sizeof cv.float32);
        }
    }

    if (whole && all_channels) {
        transition(cb, *dst, VK_IMAGE_LAYOUT_GENERAL);
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, base_level, level_count, base_layer, layer_count};
        gpu_checkpoint(cb, "clear_tex");
        p_vkCmdClearColorImage(cb, dst->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
        general_barrier(cb, *dst);
        dst->rendered = true;
        dst->uploaded = true;
        return;
    }

    // Partial region or channel-masked clear: run inside a render pass on the target slice.
    for (uint32_t l = 0; l < layer_count; l++) {
        Targets tmp{};
        tmp.color_count = 1;
        tmp.colors[0] = c.a[0];
        tmp.views.level[0] = uint8_t(base_level);
        tmp.views.layer[0] = uint16_t(base_layer + l);
        tmp.views.format[0] = uint16_t(info.view.format);
        pass_begin(cb, tmp);
        VkRect2D rect{{rx, ry}, {rw, rh}};
        if (!all_channels && info.kind == 0) {
            float rgba[4];
            std::memcpy(rgba, info.color_bits, 16);
            if (!mask_clear(cb, tmp, 0, c.mask & 0xF, rgba, rect)) {
                VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
                a.clearValue.color = cv;
                VkClearRect cr{rect, 0, 1};
                p_vkCmdClearAttachments(cb, 1, &a, 1, &cr);
            }
        } else {
            VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
            a.clearValue.color = cv;
            VkClearRect cr{rect, 0, 1};
            p_vkCmdClearAttachments(cb, 1, &a, 1, &cr);
        }
        pass_end_only(cb, 5);
    }
    dst->rendered = true;
    dst->uploaded = true;
}

void replay_copy_buf_to_tex(VkCommandBuffer cb, const Cmd& c, const CmdList& list) {
    if (c.blob >= list.blobs.size() || list.blobs[c.blob].size() != sizeof(CopyBufTexInfo)) return;
    CopyBufTexInfo info;
    std::memcpy(&info, list.blobs[c.blob].data(), sizeof info);
    uint64_t pool_off = 0;
    MemoryPool* mp = pool_at_gpu(c.a[0], &pool_off);
    if (!mp) return;
    const uint8_t* src = reinterpret_cast<const uint8_t*>(pool_host(*mp, pool_off));
    if (!src) return;
    Texture* tx = get<Texture>(c.a[1]);
    GpuImage* dst = ensure_contents(cb, c.a[1]);
    if (!tx || !dst) return;

    uint32_t bw = 1, bh = 1, bpb = 4;
    format_block(tx->format, bw, bh, bpb);
    uint32_t level = std::min(info.dst_view.base_level, dst->levels - 1);
    bool is3d = dst->view_type == VK_IMAGE_VIEW_TYPE_3D;
    uint32_t w = uint32_t(std::max(1, info.dst[3]));
    uint32_t h = uint32_t(std::max(1, info.dst[4]));
    uint32_t d = uint32_t(std::max(1, info.dst[5]));
    uint32_t x = uint32_t(std::max(0, info.dst[0]));
    uint32_t y = uint32_t(std::max(0, info.dst[1]));
    uint32_t z = uint32_t(std::max(0, info.dst[2]));
    uint32_t lw = std::max(1u, dst->width >> level);
    uint32_t lh = std::max(1u, dst->height >> level);
    uint32_t ld = is3d ? std::max(1u, dst->depth >> level) : dst->layers;
    uint32_t base_z = is3d ? z : z + info.dst_view.min_layer;
    if (x >= lw || y >= lh || base_z >= ld) return;
    w = std::min(w, lw - x);
    h = std::min(h, lh - y);
    d = std::min(d, ld - base_z);
    uint32_t cols = (w + bw - 1) / bw;
    uint32_t rows = (h + bh - 1) / bh;
    uint64_t tight_row = uint64_t(cols) * bpb;
    uint64_t src_row = g_copy_row_stride ? g_copy_row_stride : tight_row;
    uint64_t src_slice = g_copy_image_stride ? g_copy_image_stride : src_row * rows;
    if (pool_off > mp->size) return;
    uint64_t src_need = src_slice * (d - 1) + src_row * (rows - 1) + tight_row;
    if (src_need > mp->size - pool_off) return;

    uint32_t host_bw = 1, host_bh = 1, host_bpb = 0;
    if (!vk_host_format_block(dst->format, host_bw, host_bh, host_bpb) || host_bpb == 0) {
        static std::set<VkFormat> logged_fmt;
        if (logged_fmt.insert(dst->format).second)
            log("nvn/vk: copy_buf_to_tex skipped for unsupported host VkFormat %d (tx format %#x)", int(dst->format), tx->format);
        return;
    }
    if ((host_bw > 1 || host_bh > 1) &&
        (x % host_bw != 0 || y % host_bh != 0 || (w % host_bw != 0 && x + w != lw) || (h % host_bh != 0 && y + h != lh))) {
        static std::set<uint32_t> logged_align;
        if (logged_align.insert(tx->format).second)
            log("nvn/vk: copy_buf_to_tex unaligned compressed region (%u,%u %ux%u in %ux%u fmt %#x): skipped",
                x, y, w, h, lw, lh, tx->format);
        return;
    }
    uint64_t host_cols = (w + host_bw - 1) / host_bw;
    uint64_t host_rows = (h + host_bh - 1) / host_bh;
    uint64_t host_need = host_cols * host_rows * host_bpb * d;

    const bool widen_r11 = !dst->alpha_from_r && tx->format == 0x3f && dst->format == VK_FORMAT_R16G16B16A16_SFLOAT;
    const bool decode_bc = !dst->alpha_from_r && bc_host_decode(tx->format);
    const bool decode_astc = !dst->alpha_from_r && astc_decoded(tx->format);
    const bool astc_to_bc3 = decode_astc && (dst->format == VK_FORMAT_BC3_UNORM_BLOCK || dst->format == VK_FORMAT_BC3_SRGB_BLOCK);

    Upload u{};
    uint64_t total = 0;
    auto alloc_stage = [&](uint64_t bytes) -> bool {
        total = bytes;
        if (!total || total < host_need) return false;
        u = total > (4ull << 20) ? staging_alloc(total) : upload_alloc(total, 16);
        return u.ptr != nullptr;
    };

    if (dst->alpha_from_r) {
        if (!alloc_stage(uint64_t(w) * 4 * h * d)) return;
        for (uint32_t slice = 0; slice < d; slice++) {
            const uint8_t* sp = src + slice * src_slice;
            uint8_t* dp = u.ptr + slice * uint64_t(w) * 4 * h;
            for (uint32_t r = 0; r < h; r++) {
                const uint8_t* sr = sp + r * src_row;
                uint8_t* dr = dp + r * uint64_t(w) * 4;
                for (uint32_t px = 0; px < w; px++) {
                    dr[px * 4 + 0] = 255;
                    dr[px * 4 + 1] = 255;
                    dr[px * 4 + 2] = 255;
                    dr[px * 4 + 3] = sr[px];
                }
            }
        }
    } else if (widen_r11) {
        if (!alloc_stage(uint64_t(w) * 8 * h * d)) return;
        for (uint32_t slice = 0; slice < d; slice++) {
            const uint8_t* sp = src + slice * src_slice;
            uint8_t* dp = u.ptr + slice * uint64_t(w) * 8 * h;
            for (uint32_t r = 0; r < h; r++)
                widen_r11g11b10_copy(sp + r * src_row, dp + r * uint64_t(w) * 8, w);
        }
    } else if (decode_bc || decode_astc) {
        std::vector<uint8_t> packed(tight_row * rows * d);
        for (uint32_t slice = 0; slice < d; slice++) {
            const uint8_t* sp = src + slice * src_slice;
            uint8_t* dp = packed.data() + slice * tight_row * rows;
            for (uint32_t r = 0; r < rows; r++)
                std::memcpy(dp + r * tight_row, sp + r * src_row, size_t(tight_row));
        }
        if (decode_bc) {
            uint32_t tb = bc_decoded_bytes(tx->format);
            if (!alloc_stage(uint64_t(w) * h * d * tb)) return;
            bc_decode(tx->format, packed.data(), w, h, d, u.ptr);
        } else if (astc_to_bc3) {
            std::vector<uint8_t> rgba(uint64_t(w) * h * d * 4);
            astc_decode_image(packed.data(), w, h, d, bw, bh, tx->format >= 0x87, rgba.data());
            uint64_t bc3_bytes = uint64_t((w + 3) / 4) * ((h + 3) / 4) * 16 * d;
            if (!alloc_stage(bc3_bytes)) return;
            encode_bc3_image(rgba.data(), w, h, d, u.ptr);
        } else {
            if (!alloc_stage(uint64_t(w) * h * d * 4)) return;
            astc_decode_image(packed.data(), w, h, d, bw, bh, tx->format >= 0x87, u.ptr);
        }
    } else {
        uint64_t raw_bytes = tight_row * rows * d;
        if (!raw_bytes || raw_bytes < host_need) {
            static std::set<std::pair<uint32_t, VkFormat>> logged_short;
            if (logged_short.insert({tx->format, dst->format}).second)
                log("nvn/vk: copy_buf_to_tex short (%llu < %llu bytes, tx fmt %#x -> VkFormat %d): skipped",
                    (unsigned long long)raw_bytes, (unsigned long long)host_need, tx->format, int(dst->format));
            return;
        }
        if (!alloc_stage(raw_bytes)) return;
        for (uint32_t slice = 0; slice < d; slice++) {
            const uint8_t* sp = src + slice * src_slice;
            uint8_t* dp = u.ptr + slice * tight_row * rows;
            for (uint32_t r = 0; r < rows; r++)
                std::memcpy(dp + r * tight_row, sp + r * src_row, size_t(tight_row));
        }
    }

    transition(cb, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{};
    region.bufferOffset = u.offset;
    region.imageSubresource.aspectMask = dst->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                                             ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
                                             : dst->aspect;
    region.imageSubresource.mipLevel = level;
    region.imageSubresource.baseArrayLayer = is3d ? 0u : base_z;
    region.imageSubresource.layerCount = is3d ? 1u : d;
    region.imageOffset = {int32_t(x), int32_t(y), is3d ? int32_t(z) : 0};
    region.imageExtent = {w, h, is3d ? d : 1u};
    if (gpu_checkpoints_on()) {
        char dim[20];
        std::snprintf(dim, sizeof dim, "%ux%u", w, h);
        gpu_checkpoint(cb, "copy_b2t", dim);
    }
    p_vkCmdCopyBufferToImage(cb, u.buffer, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    dst->rendered = true;
    dst->uploaded = true;
}

NX_HLE("nvnCommandBufferCopyTextureToTexture", CopyTextureToTexture);
NX_HLE("nvnCommandBufferClearTexture", ClearTextureImpl<0>);
NX_HLE("nvnCommandBufferClearTexturei", ClearTextureImpl<1>);
NX_HLE("nvnCommandBufferClearTextureui", ClearTextureImpl<2>);
NX_HLE("nvnCommandBufferSetCopyRowStride", SetCopyRowStride);
NX_HLE("nvnCommandBufferSetCopyImageStride", SetCopyImageStride);
NX_HLE("nvnCommandBufferCopyBufferToTexture", CopyBufferToTexture);

}  // namespace nx::nvn
