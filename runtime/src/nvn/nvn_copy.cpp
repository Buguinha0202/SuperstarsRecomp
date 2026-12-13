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

uint64_t g_same_image = 0, g_same_overlap = 0;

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
    if (x >= lw || y >= lh) return;
    w = std::min(w, lw - x);
    h = std::min(h, lh - y);
    uint32_t cols = (w + bw - 1) / bw;
    uint32_t rows = (h + bh - 1) / bh;
    uint64_t tight_row = uint64_t(cols) * bpb;
    uint64_t src_row = g_copy_row_stride ? g_copy_row_stride : tight_row;
    uint64_t src_slice = g_copy_image_stride ? g_copy_image_stride : src_row * rows;
    if (pool_off + src_slice * (d - 1) + src_row * (rows - 1) + tight_row > mp->size) return;

    uint64_t dst_row = dst->alpha_from_r ? uint64_t(w) * 4 : tight_row;
    uint64_t total = dst_row * rows * d;
    if (!total) return;
    Upload u = total > (4ull << 20) ? staging_alloc(total) : upload_alloc(total, 16);
    if (!u.ptr) return;

    for (uint32_t slice = 0; slice < d; slice++) {
        const uint8_t* sp = src + slice * src_slice;
        uint8_t* dp = u.ptr + slice * dst_row * rows;
        for (uint32_t r = 0; r < rows; r++) {
            const uint8_t* sr = sp + r * src_row;
            uint8_t* dr = dp + r * dst_row;
            if (dst->alpha_from_r) {
                for (uint32_t px = 0; px < w; px++) {
                    dr[px * 4 + 0] = 255;
                    dr[px * 4 + 1] = 255;
                    dr[px * 4 + 2] = 255;
                    dr[px * 4 + 3] = sr[px];
                }
            } else {
                std::memcpy(dr, sr, size_t(tight_row));
            }
        }
    }

    transition(cb, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{};
    region.bufferOffset = u.offset;
    region.imageSubresource.aspectMask = dst->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                                             ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
                                             : dst->aspect;
    region.imageSubresource.mipLevel = level;
    region.imageSubresource.baseArrayLayer = is3d ? 0u : std::min(z + info.dst_view.min_layer, dst->layers - 1);
    region.imageSubresource.layerCount = is3d ? 1u : std::min(d, dst->layers - region.imageSubresource.baseArrayLayer);
    region.imageOffset = {int32_t(x), int32_t(y), is3d ? int32_t(z) : 0};
    region.imageExtent = {w, h, is3d ? std::min(d, std::max(1u, dst->depth >> level) - z) : 1u};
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
