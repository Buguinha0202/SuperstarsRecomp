// Standalone Switch BNTX (BC7 / ASTC 4x4 / ASTC 6x6) -> PNG / JPEG decoder for Mario Party Superstars launcher art.
// Uses the runtime's own block-linear deswizzler (nvn_tiling.cpp), ASTC decoder (nvn_astc.cpp), and stb_image_write.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "nvn_astc.h"
#include "nvn_tiling.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

namespace {

const uint16_t kPart2[64] = {
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80,
    0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000,
    0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce,
    0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c,
    0xaaaa, 0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a,
    0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996, 0xc33c, 0x9966, 0x0660,
    0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c,
    0x9336, 0x9cc6, 0x817e, 0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22,
};
const uint32_t kPart3[64] = {
    0xaa685050, 0x6a5a5040, 0x5a5a4200, 0x5450a0a8, 0xa5a50000, 0xa0a05050,
    0x5555a0a0, 0x5a5a5050, 0xaa550000, 0xaa555500, 0xaaaa5500, 0x90909090,
    0x94949494, 0xa4a4a4a4, 0xa9a59450, 0x2a0a4250, 0xa5945040, 0x0a425054,
    0xa5a5a500, 0x55a0a0a0, 0xa8a85454, 0x6a6a4040, 0xa4a45000, 0x1a1a0500,
    0x0050a4a4, 0xaaa59090, 0x14696914, 0x69691400, 0xa08585a0, 0xaa821414,
    0x50a4a450, 0x6a5a0200, 0xa9a58000, 0x5090a0a8, 0xa8a09050, 0x24242424,
    0x00aa5500, 0x24924924, 0x24499224, 0x50a50a50, 0x500aa550, 0xaaaa4444,
    0x66660000, 0xa5a0a5a0, 0x50a050a0, 0x69286928, 0x44aaaa44, 0x66666600,
    0xaa444444, 0x54a854a8, 0x95809580, 0x96969600, 0xa85454a8, 0x80959580,
    0xaa141414, 0x96960000, 0xaaaa1414, 0xa05050a0, 0xa0a5a5a0, 0x96000000,
    0x40804080, 0xa9a8a9a8, 0xaaaaaa44, 0x2a4a5254,
};
const uint8_t kAnchor2[64] = {
    15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,2,8,2,2,8,8,15,2,8,2,2,8,8,2,2,
    15,15,6,8,2,8,15,15,2,8,2,2,2,15,15,6,6,2,6,8,15,15,2,2,15,15,15,15,15,2,2,15
};
const uint8_t kAnchor3a[64] = {
    3,3,15,15,8,3,15,15,8,8,6,6,6,5,3,3,3,3,8,15,3,3,6,10,5,8,8,6,8,5,15,15,
    8,15,3,5,6,10,8,15,15,3,15,5,15,15,15,15,3,15,5,5,5,8,5,10,5,10,8,13,15,12,3,3
};
const uint8_t kAnchor3b[64] = {
    15,8,8,3,15,15,3,8,15,15,15,15,15,15,15,8,15,8,15,3,15,8,15,8,3,15,6,10,15,15,10,8,
    15,3,15,10,10,8,9,10,6,15,8,15,3,6,6,8,15,3,15,15,15,15,15,15,15,15,15,15,3,15,15,8
};
struct Mode {
    uint8_t subsets, partition_bits, rotation_bits, index_select_bits, color_bits, alpha_bits,
            endpoint_pbits, shared_pbits, index_bits, index2_bits;
};
const Mode kModes[8] = {
    {3,4,0,0,4,0,1,0,3,0}, {2,6,0,0,6,0,0,1,3,0}, {3,6,0,0,5,0,0,0,2,0}, {2,6,0,0,7,0,1,0,2,0},
    {1,0,2,1,5,6,0,0,2,3}, {1,0,2,0,7,8,0,0,2,2}, {1,0,0,0,7,7,1,0,4,0}, {2,6,0,0,5,5,1,0,2,0},
};
const uint8_t kW2[4] = {0,21,43,64};
const uint8_t kW3[8] = {0,9,18,27,37,46,55,64};
const uint8_t kW4[16] = {0,4,9,13,17,21,26,30,34,38,43,47,51,55,60,64};
const uint8_t* weights(uint32_t b) { return b == 2 ? kW2 : b == 3 ? kW3 : kW4; }

struct Reader {
    const uint8_t* b;
    uint32_t pos = 0;
    uint32_t get(uint32_t n) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < n; k++, pos++) v |= uint32_t((b[pos >> 3] >> (pos & 7)) & 1) << k;
        return v;
    }
};

void bc7_block(const uint8_t* block, uint8_t out[16][4]) {
    uint32_t mode = 0;
    while (mode < 8 && !(block[0] >> mode & 1)) mode++;
    if (mode == 8) { std::memset(out, 0, 64); return; }
    const Mode& m = kModes[mode];
    Reader r{block, mode + 1};
    uint32_t part = r.get(m.partition_bits), rot = r.get(m.rotation_bits), sel = r.get(m.index_select_bits);
    uint32_t ends = m.subsets * 2;
    uint8_t ep[6][4] = {};
    for (uint32_t c = 0; c < 3; c++)
        for (uint32_t e = 0; e < ends; e++) ep[e][c] = uint8_t(r.get(m.color_bits));
    for (uint32_t e = 0; e < ends; e++) ep[e][3] = uint8_t(m.alpha_bits ? r.get(m.alpha_bits) : 255);
    uint8_t pbit[6] = {};
    if (m.endpoint_pbits) for (uint32_t e = 0; e < ends; e++) pbit[e] = uint8_t(r.get(1));
    if (m.shared_pbits) for (uint32_t s = 0; s < m.subsets; s++) pbit[2 * s] = pbit[2 * s + 1] = uint8_t(r.get(1));
    bool has_p = m.endpoint_pbits || m.shared_pbits;
    for (uint32_t e = 0; e < ends; e++) {
        for (uint32_t c = 0; c < 4; c++) {
            uint32_t bits = c < 3 ? m.color_bits : m.alpha_bits;
            if (!bits) continue;
            uint32_t v = ep[e][c];
            if (has_p) v = (v << 1) | pbit[e], bits++;
            v <<= 8 - bits;
            ep[e][c] = uint8_t(v | (v >> bits));
        }
    }
    auto subset = [&](uint32_t i) -> uint32_t {
        return m.subsets == 2 ? (kPart2[part] >> i & 1) : m.subsets == 3 ? (kPart3[part] >> (2 * i) & 3) : 0;
    };
    auto anchor = [&](uint32_t i) {
        return i == 0 || (m.subsets == 2 && i == kAnchor2[part]) ||
               (m.subsets == 3 && (i == kAnchor3a[part] || i == kAnchor3b[part]));
    };
    uint32_t idx[16], idx2[16] = {};
    for (uint32_t i = 0; i < 16; i++) idx[i] = r.get(m.index_bits - (anchor(i) ? 1 : 0));
    if (m.index2_bits) for (uint32_t i = 0; i < 16; i++) idx2[i] = r.get(m.index2_bits - (i == 0 ? 1 : 0));
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t s = subset(i);
        const uint8_t* e0 = ep[2 * s];
        const uint8_t* e1 = ep[2 * s + 1];
        uint32_t ci = idx[i], ai = idx[i], cb = m.index_bits, ab = m.index_bits;
        if (m.index2_bits) {
            ai = idx2[i];
            ab = m.index2_bits;
            if (sel) std::swap(ci, ai), std::swap(cb, ab);
        }
        const uint8_t* wc = weights(cb);
        const uint8_t* wa = weights(ab);
        for (uint32_t c = 0; c < 3; c++) out[i][c] = uint8_t(((64 - wc[ci]) * e0[c] + wc[ci] * e1[c] + 32) >> 6);
        out[i][3] = uint8_t(((64 - wa[ai]) * e0[3] + wa[ai] * e1[3] + 32) >> 6);
        if (rot) std::swap(out[i][3], out[i][rot - 1]);
    }
}

bool ends_with_ci(const std::string& s, const char* suf) {
    const size_t n = std::strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++) {
        char a = s[s.size() - n + i];
        char b = suf[i];
        if (a >= 'A' && a <= 'Z') a = char(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = char(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 7) {
        std::fprintf(stderr, "usage: mps_art_decode <in.bin> <out.png|out.jpg> <w> <h> <fmt> <layout> [--crop]\n");
        return 1;
    }
    const std::string in_path = argv[1];
    const std::string out_path = argv[2];
    const uint32_t w = std::stoul(argv[3]);
    const uint32_t h = std::stoul(argv[4]);
    const uint32_t fmt = std::stoul(argv[5], nullptr, 0);
    const uint32_t bh_gobs = 1u << (std::stoul(argv[6], nullptr, 0) & 0xFu);
    const bool crop = argc >= 8 && std::strcmp(argv[7], "--crop") == 0;

    std::ifstream f(in_path, std::ios::binary | std::ios::ate);
    if (!f) {
        std::fprintf(stderr, "error: cannot open %s\n", in_path.c_str());
        return 2;
    }
    std::vector<uint8_t> raw(size_t(f.tellg()));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size()));

    uint32_t bw = 4, bh = 4;
    if (fmt == 0x3106) bw = 6, bh = 6;
    const uint32_t wb = (w + bw - 1) / bw;
    const uint32_t hb = (h + bh - 1) / bh;
    std::vector<uint8_t> linear(size_t(wb) * hb * 16);
    nx::nvn::deswizzle_block_linear(raw.data(), linear.data(), wb, hb, 1, 16, bh_gobs, 1);

    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    if (fmt == 0x2006) {
        for (uint32_t by = 0; by < hb; by++) {
            for (uint32_t bx = 0; bx < wb; bx++) {
                uint8_t px[16][4];
                bc7_block(linear.data() + (size_t(by) * wb + bx) * 16, px);
                for (uint32_t py = 0; py < 4; py++) {
                    const uint32_t y = by * 4 + py;
                    if (y >= h) continue;
                    for (uint32_t px_i = 0; px_i < 4; px_i++) {
                        const uint32_t x = bx * 4 + px_i;
                        if (x >= w) continue;
                        std::memcpy(rgba.data() + (size_t(y) * w + x) * 4, px[py * 4 + px_i], 4);
                    }
                }
            }
        }
    } else {
        nx::nvn::astc_decode_image(linear.data(), w, h, 1, bw, bh, true, rgba.data());
    }

    uint32_t x0 = 0, y0 = 0, x1 = w, y1 = h;
    if (crop) {
        uint32_t min_x = w, min_y = h, max_x = 0, max_y = 0;
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                if (rgba[(size_t(y) * w + x) * 4 + 3] > 0) {
                    min_x = std::min(min_x, x);
                    min_y = std::min(min_y, y);
                    max_x = std::max(max_x, x);
                    max_y = std::max(max_y, y);
                }
            }
        }
        if (min_x <= max_x && min_y <= max_y) {
            constexpr uint32_t kPad = 8;
            x0 = min_x > kPad ? min_x - kPad : 0;
            y0 = min_y > kPad ? min_y - kPad : 0;
            x1 = std::min(w, max_x + 1 + kPad);
            y1 = std::min(h, max_y + 1 + kPad);
        }
    }

    const uint32_t out_w = x1 - x0;
    const uint32_t out_h = y1 - y0;
    if (ends_with_ci(out_path, ".png")) {
        std::vector<uint8_t> cropped(size_t(out_w) * out_h * 4);
        for (uint32_t y = 0; y < out_h; y++) {
            std::memcpy(cropped.data() + size_t(y) * out_w * 4,
                        rgba.data() + (size_t(y0 + y) * w + x0) * 4, size_t(out_w) * 4);
        }
        if (!stbi_write_png(out_path.c_str(), int(out_w), int(out_h), 4, cropped.data(), int(out_w * 4))) {
            std::fprintf(stderr, "error: failed to write PNG %s\n", out_path.c_str());
            return 3;
        }
    } else {
        std::vector<uint8_t> rgb(size_t(out_w) * out_h * 3);
        for (uint32_t y = 0; y < out_h; y++) {
            for (uint32_t x = 0; x < out_w; x++) {
                const size_t si = (size_t(y0 + y) * w + (x0 + x)) * 4;
                const size_t di = (size_t(y) * out_w + x) * 3;
                rgb[di + 0] = rgba[si + 0];
                rgb[di + 1] = rgba[si + 1];
                rgb[di + 2] = rgba[si + 2];
            }
        }
        if (!stbi_write_jpg(out_path.c_str(), int(out_w), int(out_h), 3, rgb.data(), 92)) {
            std::fprintf(stderr, "error: failed to write JPEG %s\n", out_path.c_str());
            return 3;
        }
    }
    return 0;
}
