// Dynamic in-game button prompt replacement for Mario Party Superstars (Bezel Engine BFFNT atlases).
// Intercepts the 3 NintendoWare extension bitmap font sheets (hsfont_large/middle/small_extension.bffnt)
// when uploaded as BC7 textures, decodes them once on the CPU, and synthesizes crisp RGBA8 variants
// for Xbox, PlayStation, Keyboard and Steam using embedded Nunito ExtraBold (stb_truetype) + isotropic
// 4x-SSAA SDF shapes, while keeping every non-button glyph (coins, stars, hearts, sticks, D-pad)
// untouched. Swaps the bound VkImageView live in sampled_view() with zero restart.
// Each button cell shows the physical button the player's bindings put that game action on (button_labels.h);
// when the bindings change, a worker thread redraws the atlases from the kept decode and the next out-of-pass use
// of each atlas uploads them, so a preset switch or remap neither needs a restart nor stalls a frame on the drawing.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <memory>
#include <thread>
#include <vector>

#include "nvn_vk.h"
#include "../button_labels.h"
#include "../platform.h"

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../../../third_party/imgui/imstb_truetype.h"

namespace nx::nvn {

using namespace nx::vk;

namespace {

#if defined(__has_embed)
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#endif
#if __has_embed("../../../third_party/fonts/Nunito/Nunito-ExtraBold.ttf")
static constexpr uint8_t kNunitoExtraBold[] = {
#embed "../../../third_party/fonts/Nunito/Nunito-ExtraBold.ttf"
};
#define NX_HAS_BUTTON_TTF 1
#endif
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#endif
#ifndef NX_HAS_BUTTON_TTF
#define NX_HAS_BUTTON_TTF 0
#endif

struct AtlasSpec {
    const char* name;
    uint32_t width;
    uint32_t height;
    uint32_t cell_w;
    uint32_t cell_h;
    uint32_t cols;
    uint32_t rows;
    uint32_t first_btn_idx;  // Index of 'A' in upright BFFNT grid (A,B,X,Y,L,R,ZL,ZR,SL,SR,+,-)
    uint64_t fnv_4k;
};

constexpr AtlasSpec kAtlases[] = {
    {"large",  1024, 1024, 173, 150, 5,  6, 5, 0xE98C2F4C41DC7756ULL},
    {"middle",  512, 1024,  87,  81, 5, 12, 4, 0x423323595F1A28FFULL},
    {"small",   512, 1024,  68,  69, 7, 14, 5, 0x27AA3F1F07692325ULL},
};

// Variant atlases, by the prompt style each one draws: Xbox, PlayStation, Keyboard, Steam. The Steam Deck (5) and
// the Steam Controller (6) print the same labels, so they share the Steam atlas.
constexpr int kVariantStyles[] = {2, 3, 4, 5};
constexpr int kVariantCount = int(sizeof kVariantStyles / sizeof kVariantStyles[0]);

int variant_for_style(int style) {
    if (style == 6) style = 5;
    for (int v = 0; v < kVariantCount; ++v)
        if (kVariantStyles[v] == style) return v;
    return -1;  // 1 = original Nintendo atlas
}

using Bindings = std::array<int, 16>;  // overlay::Control -> overlay::Physical (ButtonPromptConfig::bindings)

// What a set of bindings changes in the atlas: the physical button of each cell, 4 bits per action.
uint64_t bindings_key(const Bindings& bindings) {
    uint64_t key = 0;
    for (int cell = 0; cell < kAtlasCells; ++cell)
        if (const int action = atlas_cell_action(cell); action >= 0)
            key |= uint64_t(atlas_cell_physical(cell, bindings) & 15) << (4 * action);
    return key;
}

struct VariantSet {
    VkImage src_image = VK_NULL_HANDLE;
    GpuImage variants[kVariantCount];          // one per kVariantStyles entry
    VkImageView array_views[kVariantCount]{};  // 2D_ARRAY views of variants[] for shaders declaring sampler2DArray
    const AtlasSpec* spec = nullptr;
    std::shared_ptr<const std::vector<uint8_t>> base;  // the decoded original, to redraw from
    uint64_t key = 0;                                  // bindings_key() the variants were drawn with
};
static_assert(sizeof(GpuImage::button_views) / sizeof(VkImageView) == kVariantCount);

// Variants redrawn for new bindings by the worker; rgba[v] is empty for Keyboard, which bindings do not change.
// A redraw belongs to the atlas with its src_image AND base: a handle alone can be freed and reused by another atlas
// (of another size) while the worker draws.
struct Redraw {
    VkImage src_image = VK_NULL_HANDLE;
    std::shared_ptr<const std::vector<uint8_t>> base;
    uint64_t key = 0;
    std::vector<uint8_t> rgba[kVariantCount];
};

std::mutex g_lock;
std::vector<VariantSet> g_sets;
std::vector<std::pair<uint64_t, VariantSet>> g_retired_sets;
std::atomic<int> g_live_style{1};  // refreshed once per frame in gpu_present() for lock-free sampled_view()
Bindings g_live_bindings{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};  // under g_lock
std::vector<Redraw> g_drawn;  // finished by the worker, published at the next frame start (under g_lock)
// Published redraws, each uploaded at its atlas's next use outside a render pass (under g_lock). Only the frame start
// changes which atlases are waiting, so button_icons_ready() and button_icons_view() agree within a draw.
std::vector<Redraw> g_waiting;
std::atomic<bool> g_any_waiting{false};
std::atomic<bool> g_worker_busy{false};
struct Worker {
    std::thread thread;
    ~Worker() {
        if (thread.joinable()) thread.join();
    }
} g_worker;

uint64_t fnv1a_64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

// ---- Isotropic 2D SDF primitives in pixel-aspect-preserved space ----

float sd_circle(float px, float py, float cx, float cy, float r) {
    return std::hypot(px - cx, py - cy) - r;
}

float sd_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    const float qx = std::fabs(px - cx) - (hx - r);
    const float qy = std::fabs(py - cy) - (hy - r);
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::hypot(ox, oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

float sd_segment(float px, float py, float ax, float ay, float bx, float by, float thick) {
    const float pax = px - ax, pay = py - ay;
    const float bax = bx - ax, bay = by - ay;
    const float denom = bax * bax + bay * bay;
    const float h = denom > 1e-6f ? std::clamp((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    return std::hypot(pax - bax * h, pay - bay * h) - thick;
}

float sd_ring(float px, float py, float cx, float cy, float r, float half_w) {
    return std::fabs(std::hypot(px - cx, py - cy) - r) - half_w;
}

// A cell's glyph: the overlay::Physical button it is drawn as (button_labels.h), or for Keyboard (style 4)
// the cell itself, whose keycaps are labelled per game action. Keyboard keeps its per-action keycaps for now: its
// labels come from the default key bindings, which is a separate concern from the pad's physical buttons.
bool is_face(int glyph) { return glyph <= overlay::PhyNorth; }
bool is_start_back(int glyph) { return glyph == overlay::PhyStart || glyph == overlay::PhyBack; }
bool is_stick(int glyph) { return glyph == overlay::PhyStickL || glyph == overlay::PhyStickR; }
bool is_dpad(int glyph) { return glyph >= overlay::PhyLeft; }

// D-pad arm centre for a direction (dy grows downwards on screen).
void dpad_arm(int glyph, float s, float& ax, float& ay) {
    ax = glyph == overlay::PhyLeft ? -s * 0.6f : glyph == overlay::PhyRight ? s * 0.6f : 0.0f;
    ay = glyph == overlay::PhyUp ? -s * 0.6f : glyph == overlay::PhyDown ? s * 0.6f : 0.0f;
}

// Outer shape SDF in pixel-centered coordinates (dx, dy) around (0,0), with half-extents (hx, hy).
float eval_outer_sdf(int style, int glyph, float dx, float dy, float hx, float hy) {
    const float s = std::min(hx, hy);
    if (style == 4) {  // Keyboard keycap
        return sd_box(dx, dy, 0.0f, 0.0f, hx * 0.96f, hy * 0.94f, s * 0.42f);
    }
    // Xbox and Steam: round face, Menu / View and stick buttons, monochrome like every variant
    if (is_face(glyph) || is_stick(glyph) || (style != 3 && is_start_back(glyph))) {
        return sd_circle(dx, dy, 0.0f, 0.0f, s * (is_start_back(glyph) ? 0.94f : 0.96f));
    }
    if (is_start_back(glyph)) {  // PlayStation Options / Create pill
        return sd_box(dx, dy, 0.0f, 0.0f, hx * 0.96f, hy * 0.72f, s * 0.62f);
    }
    if (is_dpad(glyph)) {  // a plus
        return std::min(sd_box(dx, dy, 0.0f, 0.0f, s * 0.34f, s * 0.94f, s * 0.1f),
                        sd_box(dx, dy, 0.0f, 0.0f, s * 0.94f, s * 0.34f, s * 0.1f));
    }
    // Bumpers / triggers (LB/RB/LT/RT, L1/R1/L2/R2)
    return sd_box(dx, dy, 0.0f, 0.0f, hx * 0.96f, hy * 0.86f, s * 0.56f);
}

// Geometric cutout SDF for PlayStation face shapes, Menu/View icons and the d-pad (isotropic in pixel space).
// Returns < 0 inside the cutout (transparent), >= 0 outside.
float eval_symbol_cutout_sdf(int style, int glyph, float dx, float dy, float s) {
    if (style == 4) return 1e9f;
    if (style == 3 && is_face(glyph)) {
        const float sw = s * 0.135f;
        if (glyph == overlay::PhySouth) {  // Cross
            const float r = s * 0.46f;
            return std::min(sd_segment(dx, dy, -r, -r, r, r, sw),
                            sd_segment(dx, dy, r, -r, -r, r, sw));
        }
        if (glyph == overlay::PhyEast) {  // Circle
            return sd_ring(dx, dy, 0.0f, 0.0f, s * 0.48f, sw);
        }
        if (glyph == overlay::PhyWest) {  // Square
            const float r = s * 0.43f;
            return std::fabs(sd_box(dx, dy, 0.0f, 0.0f, r, r, s * 0.04f)) - sw;
        }
        // Triangle
        const float r = s * 0.52f;
        const float y_top = -r * 0.94f;
        const float y_bot = r * 0.74f;
        const float x_bot = r * 0.96f;
        return std::min({sd_segment(dx, dy, 0.0f, y_top, -x_bot, y_bot, sw),
                         sd_segment(dx, dy, -x_bot, y_bot, x_bot, y_bot, sw),
                         sd_segment(dx, dy, x_bot, y_bot, 0.0f, y_top, sw)});
    }
    if (glyph == overlay::PhyStart) {  // Menu / Options (3 clean horizontal bars)
        const float bw = s * 0.44f;
        const float bh = s * 0.095f;
        const float sp = s * 0.34f;
        float d = sd_segment(dx, dy, -bw, -sp, bw, -sp, bh);
        d = std::min(d, sd_segment(dx, dy, -bw, 0.0f, bw, 0.0f, bh));
        d = std::min(d, sd_segment(dx, dy, -bw, sp, bw, sp, bh));
        return d;
    }
    if (glyph == overlay::PhyBack) {  // View / Share (2 overlapping squares)
        const float sw = s * 0.085f;
        const float r = s * 0.25f;
        const float off = s * 0.14f;
        const float r1 = std::fabs(sd_box(dx, dy, -off, -off, r, r, s * 0.03f)) - sw;
        const float r2 = std::fabs(sd_box(dx, dy, off, off, r, r, s * 0.03f)) - sw;
        return std::min(r1, r2);
    }
    if (is_dpad(glyph)) {  // hollow arms but the bound direction's
        float d = 1e9f;
        for (int arm = overlay::PhyLeft; arm <= overlay::PhyDown; ++arm) {
            if (arm == glyph) continue;
            float ax = 0.0f, ay = 0.0f;
            dpad_arm(arm, s, ax, ay);
            const bool across = ay == 0.0f;
            d = std::min(d, sd_box(dx, dy, ax, ay, s * (across ? 0.24f : 0.2f), s * (across ? 0.2f : 0.24f), 0.0f));
        }
        return d;
    }
    return 1e9f;
}

const char* label_for(int style, int glyph) {
    if (style == 4) {
        static constexpr const char* kKb[12] = {"SPC", "SHF", "J", "K", "Q", "E", "Z", "C", "Q", "E", "ENT", "ESC"};
        return kKb[glyph];
    }
    return physical_label(style, glyph);
}

// Rasterize crisp text with embedded Nunito ExtraBold and punch it out of the button alpha channel.
void punch_ttf_text(const stbtt_fontinfo& font, const char* text, float cx, float cy, float max_w, float max_h,
                    uint32_t W, uint32_t H, uint32_t clip_x0, uint32_t clip_y0, uint32_t clip_x1, uint32_t clip_y1,
                    std::vector<uint8_t>& out_rgba) {
    const int n = int(std::strlen(text));
    if (n <= 0) return;

    // Pick pixel height that fits cleanly inside the button (bigger for 1-char, snug for 2/3-char).
    float target_px = max_h * (n == 1 ? 0.78f : (n == 2 ? 0.62f : 0.46f));
    float scale = stbtt_ScaleForPixelHeight(&font, target_px);

    // Measure total advance width and tight vertical ink bounds.
    auto measure = [&](float sc, int& total_adv, int& min_y, int& max_y) {
        total_adv = 0;
        min_y = 100000;
        max_y = -100000;
        for (int i = 0; i < n; ++i) {
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&font, text[i], &adv, &lsb);
            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            stbtt_GetCodepointBitmapBox(&font, text[i], sc, sc, &x0, &y0, &x1, &y1);
            min_y = std::min(min_y, y0);
            max_y = std::max(max_y, y1);
            total_adv += int(std::lround(adv * sc));
            if (i + 1 < n) total_adv += int(std::lround(stbtt_GetCodepointKernAdvance(&font, text[i], text[i + 1]) * sc));
        }
    };

    int total_adv = 0, min_y = 0, max_y = 0;
    measure(scale, total_adv, min_y, max_y);
    const float avail_w = max_w * (n >= 3 ? 0.84f : 0.76f);
    if (total_adv > 0 && float(total_adv) > avail_w) {
        scale *= avail_w / float(total_adv);
        measure(scale, total_adv, min_y, max_y);
    }

    const float start_x = cx - 0.5f * float(total_adv);
    const float baseline_y = cy - 0.5f * float(min_y + max_y);

    float pen_x = start_x;
    std::vector<uint8_t> glyph_buf;
    for (int i = 0; i < n; ++i) {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&font, text[i], &adv, &lsb);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetCodepointBitmapBox(&font, text[i], scale, scale, &x0, &y0, &x1, &y1);
        const int gw = x1 - x0;
        const int gh = y1 - y0;
        if (gw > 0 && gh > 0) {
            glyph_buf.assign(size_t(gw) * gh, 0);
            stbtt_MakeCodepointBitmap(&font, glyph_buf.data(), gw, gh, gw, scale, scale, text[i]);
            const int dst_x0 = int(std::lround(pen_x)) + x0;
            const int dst_y0 = int(std::lround(baseline_y)) + y0;
            for (int gy = 0; gy < gh; ++gy) {
                const int py = dst_y0 + gy;
                if (py < int(clip_y0) || py >= int(clip_y1)) continue;
                const uint32_t y_gpu = H - 1u - uint32_t(py);
                for (int gx = 0; gx < gw; ++gx) {
                    const int px = dst_x0 + gx;
                    if (px < int(clip_x0) || px >= int(clip_x1)) continue;
                    const uint8_t cov = glyph_buf[size_t(gy) * gw + gx];
                    if (cov == 0) continue;
                    uint8_t* p = out_rgba.data() + (size_t(y_gpu) * W + uint32_t(px)) * 4u;
                    // Punch out glyph coverage from button alpha for crisp transparent cutout.
                    p[3] = uint8_t((uint32_t(p[3]) * (255u - cov) + 127u) / 255u);
                }
            }
        }
        pen_x += float(adv) * scale;
        if (i + 1 < n) pen_x += float(stbtt_GetCodepointKernAdvance(&font, text[i], text[i + 1])) * scale;
    }
}

void render_variant_atlas(const std::vector<uint8_t>& base_rgba, const AtlasSpec& spec, int style,
                          const Bindings& bindings, std::vector<uint8_t>& out_rgba) {
    out_rgba = base_rgba;
    const uint32_t W = spec.width;
    const uint32_t H = spec.height;

    stbtt_fontinfo font{};
    bool has_font = false;
#if NX_HAS_BUTTON_TTF
    has_font = stbtt_InitFont(&font, kNunitoExtraBold, stbtt_GetFontOffsetForIndex(kNunitoExtraBold, 0)) != 0;
#endif

    auto px_at = [&](uint32_t x, uint32_t y_up) -> uint8_t* {
        const uint32_t y_gpu = H - 1u - y_up;
        return out_rgba.data() + (size_t(y_gpu) * W + x) * 4u;
    };
    auto base_at = [&](uint32_t x, uint32_t y_up) -> const uint8_t* {
        const uint32_t y_gpu = H - 1u - y_up;
        return base_rgba.data() + (size_t(y_gpu) * W + x) * 4u;
    };

    for (int btn = 0; btn < 12; ++btn) {
        const uint32_t idx = spec.first_btn_idx + uint32_t(btn);
        const uint32_t row = idx / spec.cols;
        const uint32_t col = idx % spec.cols;
        const uint32_t x0 = 1u + col * (spec.cell_w + 1u);
        const uint32_t y0 = 1u + row * (spec.cell_h + 1u);
        const uint32_t x1 = std::min(W, x0 + spec.cell_w);
        const uint32_t y1 = std::min(H, y0 + spec.cell_h);

        // Measure exact bounding box of original button pixels so alignment & advance width match 100%.
        uint32_t bx0 = x1, by0 = y1, bx1 = x0, by1 = y0;
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                if (base_at(x, y)[3] > 24) {
                    bx0 = std::min(bx0, x);
                    by0 = std::min(by0, y);
                    bx1 = std::max(bx1, x + 1u);
                    by1 = std::max(by1, y + 1u);
                }
            }
        }
        if (bx0 >= bx1 || by0 >= by1) continue;

        // Clear cell to transparent white (RGB=255, A=0) so bilinear filtering never produces dark fringes.
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                uint8_t* p = px_at(x, y);
                p[0] = p[1] = p[2] = 255;
                p[3] = 0;
            }
        }

        float cx = 0.5f * float(bx0 + bx1);
        float cy = 0.5f * float(by0 + by1);
        float hw = 0.5f * float(bx1 - bx0);
        float hh = 0.5f * float(by1 - by0);
        if (btn >= 10) {
            const float side = std::max(hw, hh);
            hw = std::min(side, 0.5f * float(spec.cell_w) - 1.0f);
            hh = std::min(side, 0.5f * float(spec.cell_h) - 1.0f);
            cx = std::clamp(cx, float(x0) + hw, float(x1) - hw);
            cy = std::clamp(cy, float(y0) + hh, float(y1) - hh);
        }

        const float s = std::min(hw, hh);
        const int glyph = style == 4 ? btn : atlas_cell_physical(btn, bindings);
        const char* lbl = label_for(style, glyph);
        const bool is_geom_symbol = (lbl == nullptr);

        const uint32_t rx0 = std::max(x0, uint32_t(std::max(0.0f, std::floor(cx - hw - 1.0f))));
        const uint32_t ry0 = std::max(y0, uint32_t(std::max(0.0f, std::floor(cy - hh - 1.0f))));
        const uint32_t rx1 = std::min(x1, uint32_t(std::ceil(cx + hw + 1.0f)));
        const uint32_t ry1 = std::min(y1, uint32_t(std::ceil(cy + hh + 1.0f)));

        // 4x4 supersampled isotropic SDF for outer button shape (+ geometric symbols when applicable).
        for (uint32_t y = ry0; y < ry1; ++y) {
            for (uint32_t x = rx0; x < rx1; ++x) {
                int inside = 0;
                for (int sy = 0; sy < 4; ++sy) {
                    const float dy = (float(y) + (float(sy) + 0.5f) * 0.25f) - cy;
                    for (int sx = 0; sx < 4; ++sx) {
                        const float dx = (float(x) + (float(sx) + 0.5f) * 0.25f) - cx;
                        float d = eval_outer_sdf(style, glyph, dx, dy, hw, hh);
                        if (is_geom_symbol) {
                            const float cut = eval_symbol_cutout_sdf(style, glyph, dx, dy, s);
                            d = std::max(d, -cut);
                        }
                        if (d < 0.0f) ++inside;
                    }
                }
                uint8_t* p = px_at(x, y);
                p[0] = p[1] = p[2] = 255;
                p[3] = uint8_t((inside * 255 + 8) / 16);
            }
        }

        // Punch crisp Nunito ExtraBold label into the button silhouette.
        if (lbl && has_font) {
            punch_ttf_text(font, lbl, cx, cy, hw * 2.0f, hh * 2.0f, W, H, x0, y0, x1, y1, out_rgba);
        }
    }
}

bool create_rgba_image(VkCommandBuffer cb, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba, GpuImage& img,
                       VkImageView* out_array_view) {
    VkDevice d = vk_device();
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (p_vkCreateImage(d, &ci, nullptr, &img.image) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    p_vkGetImageMemoryRequirements(d, img.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (p_vkAllocateMemory(d, &ai, nullptr, &img.memory) != VK_SUCCESS) {
        p_vkDestroyImage(d, img.image, nullptr);
        img = GpuImage{};
        return false;
    }
    p_vkBindImageMemory(d, img.image, img.memory, 0);

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (p_vkCreateImageView(d, &vi, nullptr, &img.view) != VK_SUCCESS) {
        p_vkFreeMemory(d, img.memory, nullptr);
        p_vkDestroyImage(d, img.image, nullptr);
        img = GpuImage{};
        return false;
    }
    if (out_array_view) {
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        if (p_vkCreateImageView(d, &vi, nullptr, out_array_view) != VK_SUCCESS) {
            p_vkDestroyImageView(d, img.view, nullptr);
            p_vkFreeMemory(d, img.memory, nullptr);
            p_vkDestroyImage(d, img.image, nullptr);
            img = GpuImage{};
            *out_array_view = VK_NULL_HANDLE;
            return false;
        }
    }

    img.format = ci.format;
    img.width = w;
    img.height = h;
    img.levels = 1;
    img.layers = 1;
    img.depth = 1;
    img.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    img.view_type = VK_IMAGE_VIEW_TYPE_2D;
    img.uploaded = true;

    Upload u = upload_alloc(rgba.size(), 16);
    std::memcpy(u.ptr, rgba.data(), rgba.size());
    VkBufferImageCopy copy{};
    copy.bufferOffset = u.offset;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {w, h, 1};
    transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    p_vkCmdCopyBufferToImage(cb, u.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    transition(cb, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}

void destroy_img(GpuImage& img) {
    VkDevice d = vk_device();
    if (img.view) p_vkDestroyImageView(d, img.view, nullptr);
    if (img.image) p_vkDestroyImage(d, img.image, nullptr);
    if (img.memory) p_vkFreeMemory(d, img.memory, nullptr);
    img = GpuImage{};
}

void destroy_variant_set(VariantSet& set) {
    VkDevice d = vk_device();
    for (int s = 0; s < kVariantCount; ++s) {
        if (set.array_views[s]) p_vkDestroyImageView(d, set.array_views[s], nullptr);
        set.array_views[s] = VK_NULL_HANDLE;
        destroy_img(set.variants[s]);
    }
    set.src_image = VK_NULL_HANDLE;
}

void drain_retired_sets(bool allow_sync_drain) {
    std::vector<VariantSet> dead;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        if (g_retired_sets.empty()) return;
        const bool is_async = async_gpu();
        if (!is_async && !allow_sync_drain) return;
        const uint64_t completed = is_async ? frame_completed() : UINT64_MAX;
        size_t keep = 0;
        for (size_t i = 0; i < g_retired_sets.size(); ++i) {
            if (g_retired_sets[i].first <= completed) {
                dead.push_back(g_retired_sets[i].second);
            } else {
                g_retired_sets[keep++] = g_retired_sets[i];
            }
        }
        g_retired_sets.resize(keep);
    }
    for (auto& s : dead) destroy_variant_set(s);
}

// The atlas a redraw belongs to, if it still exists (under g_lock).
VariantSet* set_of_locked(const Redraw& r) {
    for (VariantSet& set : g_sets)
        if (set.src_image == r.src_image && set.base == r.base) return &set;
    return nullptr;
}

void forget_redraws_locked(VkImage image) {
    for (auto* list : {&g_drawn, &g_waiting})
        list->erase(std::remove_if(list->begin(), list->end(), [&](const Redraw& r) { return r.src_image == image; }),
                    list->end());
    g_any_waiting.store(!g_waiting.empty(), std::memory_order_relaxed);
}

// At a frame start: publishes the worker's redraws for the current bindings (older ones are dropped) and, when the
// worker is idle, hands it every atlas still drawn for other bindings.
void schedule_redraws(const Bindings& bindings) {
    const uint64_t key = bindings_key(bindings);
    struct Job {
        VkImage src_image;
        const AtlasSpec* spec;
        std::shared_ptr<const std::vector<uint8_t>> base;
    };
    std::vector<Job> jobs;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_live_bindings = bindings;
        for (Redraw& r : g_drawn) {
            if (r.key != key || !set_of_locked(r)) continue;
            const VkImage src = r.src_image;
            g_waiting.erase(std::remove_if(g_waiting.begin(), g_waiting.end(),
                                           [&](const Redraw& w) { return w.src_image == src; }),
                            g_waiting.end());
            g_waiting.push_back(std::move(r));
        }
        g_drawn.clear();
        g_waiting.erase(
            std::remove_if(g_waiting.begin(), g_waiting.end(),
                           [&](const Redraw& w) { return w.key != key || !set_of_locked(w); }),
            g_waiting.end());
        g_any_waiting.store(!g_waiting.empty(), std::memory_order_relaxed);
        if (g_worker_busy.load(std::memory_order_acquire)) return;
        for (const VariantSet& set : g_sets) {
            const bool waiting = std::any_of(g_waiting.begin(), g_waiting.end(),
                                             [&](const Redraw& w) { return w.src_image == set.src_image; });
            if (set.key != key && !waiting && set.spec && set.base) jobs.push_back({set.src_image, set.spec, set.base});
        }
        if (jobs.empty()) return;
        g_worker_busy.store(true, std::memory_order_relaxed);
    }
    if (g_worker.thread.joinable()) g_worker.thread.join();  // done: it cleared g_worker_busy last
    g_worker.thread = std::thread([jobs = std::move(jobs), bindings, key] {
        for (const Job& job : jobs) {
            Redraw r;
            r.src_image = job.src_image, r.base = job.base, r.key = key;
            for (int v = 0; v < kVariantCount; ++v)
                if (kVariantStyles[v] != 4)
                    render_variant_atlas(*job.base, *job.spec, kVariantStyles[v], bindings, r.rgba[v]);
            std::lock_guard<std::mutex> lk(g_lock);
            if (set_of_locked(r)) g_drawn.push_back(std::move(r));  // else forgotten or re-uploaded meanwhile
        }
        g_worker_busy.store(false, std::memory_order_release);
    });
}

// Uploads a waiting redraw of this atlas into new images and swaps them in; the replaced ones are retired until the
// GPU is done with them, as on a re-upload. The Keyboard variant does not depend on the bindings and is kept.
void apply_redraw(VkCommandBuffer cb, GpuImage& img) {
    Redraw r;
    VariantSet old;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = std::find_if(g_waiting.begin(), g_waiting.end(),
                               [&](const Redraw& w) { return w.src_image == img.image; });
        if (it == g_waiting.end()) return;
        r = std::move(*it);
        g_waiting.erase(it);
        g_any_waiting.store(!g_waiting.empty(), std::memory_order_relaxed);
        const VariantSet* current = set_of_locked(r);
        if (!current || !current->spec) return;
        old = *current;
    }
    const size_t bytes = size_t(old.spec->width) * old.spec->height * 4;
    for (const auto& rgba : r.rgba)
        if (!rgba.empty() && rgba.size() != bytes) return;
    VariantSet set = old, retired = old;
    // The images made so far when one fails: their uploads are already recorded in cb, so they are retired like
    // replaced ones, never destroyed now. The atlas keeps its current variants.
    VariantSet made;
    set.key = r.key;
    for (int v = 0; v < kVariantCount; ++v) {
        if (r.rgba[v].empty()) {
            retired.variants[v] = GpuImage{}, retired.array_views[v] = VK_NULL_HANDLE;  // still in use
            continue;
        }
        set.variants[v] = GpuImage{}, set.array_views[v] = VK_NULL_HANDLE;
        if (!create_rgba_image(cb, old.spec->width, old.spec->height, r.rgba[v], set.variants[v], &set.array_views[v])) {
            std::lock_guard<std::mutex> lk(g_lock);
            g_retired_sets.push_back({frame_recording_serial(), made});
            return;
        }
        made.variants[v] = set.variants[v], made.array_views[v] = set.array_views[v];
    }
    {
        std::lock_guard<std::mutex> lk(g_lock);
        VariantSet* live = set_of_locked(r);
        g_retired_sets.push_back({frame_recording_serial(), live ? retired : made});
        if (!live) return;
        *live = set;
    }
    for (int v = 0; v < kVariantCount; ++v) {
        img.button_views[v] = set.variants[v].view;
        img.button_array_views[v] = set.array_views[v];
    }
}

}  // namespace

void button_icons_begin_frame() {
    const plat::ButtonPromptConfig cfg = plat::button_prompt_config();
    g_live_style.store(cfg.style, std::memory_order_relaxed);
    schedule_redraws(cfg.bindings);
    drain_retired_sets(true);
}

void button_icons_on_upload(VkCommandBuffer cb, const Texture& t, GpuImage& img,
                            const uint8_t* linear_blocks, size_t linear_size) {
    if (!linear_blocks || !t.memory || t.storage_size < 4096) return;
    if (img.height != 1024 || (img.width != 1024 && img.width != 512)) return;

    const uint64_t h4k = fnv1a_64(reinterpret_cast<const uint8_t*>(t.memory), 4096);
    const AtlasSpec* matched = nullptr;
    for (const auto& spec : kAtlases) {
        if (spec.width == img.width && spec.height == img.height && spec.fnv_4k == h4k) {
            matched = &spec;
            break;
        }
    }
    if (!matched) return;

    const size_t expected_bc = size_t(matched->width / 4) * (matched->height / 4) * 16;
    if (linear_size < expected_bc) return;

    auto base = std::make_shared<std::vector<uint8_t>>(size_t(matched->width) * matched->height * 4);
    bc_decode(t.format, linear_blocks, matched->width, matched->height, 1, base->data());
    Bindings bindings;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        bindings = g_live_bindings;
    }

    VariantSet set;
    set.src_image = img.image;
    set.spec = matched;
    set.base = base;
    set.key = bindings_key(bindings);
    bool ok = true;
    for (int s = 0; s < kVariantCount; ++s) {
        std::vector<uint8_t> var_rgba;
        render_variant_atlas(*base, *matched, kVariantStyles[s], bindings, var_rgba);
        if (!create_rgba_image(cb, matched->width, matched->height, var_rgba, set.variants[s], &set.array_views[s])) {
            ok = false;
            break;
        }
    }
    if (!ok) {
        destroy_variant_set(set);
        return;
    }

    img.is_button_atlas = true;
    for (int s = 0; s < kVariantCount; ++s) {
        img.button_views[s] = set.variants[s].view;
        img.button_array_views[s] = set.array_views[s];
    }
    // Transition the original image to SHADER_READ_ONLY_OPTIMAL now so sampled_ready() never breaks render passes
    // when button_icons_view() substitutes an alternate view before sampled_view()'s own transition().
    transition(cb, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    bool replaced = false;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        forget_redraws_locked(img.image);  // drawn just now for the current bindings
        for (auto& existing : g_sets) {
            if (existing.src_image == img.image) {
                g_retired_sets.push_back({frame_recording_serial(), existing});
                existing = set;
                replaced = true;
                break;
            }
        }
        if (!replaced) g_sets.push_back(set);
    }
    if (replaced) {
        drain_retired_sets(false);
        log("nvn/buttons: refreshed dynamic button atlas (%s %ux%u)", matched->name, matched->width, matched->height);
        return;
    }
    log("nvn/buttons: dynamic button atlas ready (%s %ux%u -> Xbox / PlayStation / Keyboard / Steam, Nunito)",
        matched->name, matched->width, matched->height);
}

bool button_icons_ready(const GpuImage& img) {
    if (!img.is_button_atlas || !g_any_waiting.load(std::memory_order_relaxed)) return true;
    std::lock_guard<std::mutex> lk(g_lock);
    return std::none_of(g_waiting.begin(), g_waiting.end(), [&](const Redraw& w) { return w.src_image == img.image; });
}

VkImageView button_icons_view(VkCommandBuffer cb, GpuImage& img, VkImageViewType want_type) {
    if (!img.is_button_atlas) return VK_NULL_HANDLE;
    // In every style (the Nintendo one too): a waiting atlas is not ready and would end every pass sampling it.
    if (g_any_waiting.load(std::memory_order_relaxed) && !pass_open()) apply_redraw(cb, img);
    const int v = variant_for_style(g_live_style.load(std::memory_order_relaxed));
    if (v < 0) return VK_NULL_HANDLE;
    if (want_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY) return img.button_array_views[v];
    if (want_type == VK_IMAGE_VIEW_TYPE_2D) return img.button_views[v];
    return VK_NULL_HANDLE;
}

void button_icons_forget_image(VkImage image) {
    if (!image) return;
    std::lock_guard<std::mutex> lk(g_lock);
    forget_redraws_locked(image);
    for (size_t i = 0; i < g_sets.size();) {
        if (g_sets[i].src_image == image) {
            g_retired_sets.push_back({frame_recording_serial(), g_sets[i]});
            g_sets[i] = g_sets.back();
            g_sets.pop_back();
        } else {
            ++i;
        }
    }
}

void button_icons_release() {
    if (g_worker.thread.joinable()) g_worker.thread.join();
    std::lock_guard<std::mutex> lk(g_lock);
    g_drawn.clear(), g_waiting.clear();
    g_any_waiting.store(false, std::memory_order_relaxed);
    for (auto& s : g_sets) destroy_variant_set(s);
    g_sets.clear();
    for (auto& [_, s] : g_retired_sets) destroy_variant_set(s);
    g_retired_sets.clear();
}

}  // namespace nx::nvn
