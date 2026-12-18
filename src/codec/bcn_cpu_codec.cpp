// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  CPU BC1 / BC3 / BC5 / BC7 Codec Implementation
// ═══════════════════════════════════════════════════════════════════
#include "codec/bcn_cpu_codec.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "codec/cpu_parallel.h"
#include "core/bcn_utils.h"

namespace vstc {

namespace {

inline uint8_t ClampU8(int v) noexcept {
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

inline uint8_t UnquantizeEndpoint(int val, int bits, bool pbit, bool has_pbit) noexcept {
    if (has_pbit) {
        val = (val << 1) | (pbit ? 1 : 0);
        ++bits;
    }
    val <<= (8 - bits);
    return static_cast<uint8_t>(val | (val >> bits));
}

inline uint8_t InterpolateWeight(int e0, int e1, int w) noexcept {
    return static_cast<uint8_t>((e0 * (64 - w) + e1 * w + 32) >> 6);
}

struct BitReader128 {
    uint64_t lo = 0;
    uint64_t hi = 0;
    uint32_t pos = 0;

    uint32_t Read(uint32_t bits) noexcept {
        if (bits == 0) return 0;
        uint32_t out = 0;
        for (uint32_t i = 0; i < bits; ++i) {
            const uint32_t idx = pos + i;
            const uint64_t bit = (idx < 64u) ? ((lo >> idx) & 1ull) : ((hi >> (idx - 64u)) & 1ull);
            out |= static_cast<uint32_t>(bit << i);
        }
        pos += bits;
        return out;
    }
};

void DecodeBC1Block(const uint8_t* blk, uint8_t out_px[16][4], bool keep_alpha) noexcept {
    uint16_t c0 = 0, c1 = 0;
    uint32_t idx_bits = 0;
    std::memcpy(&c0, blk + 0, 2);
    std::memcpy(&c1, blk + 2, 2);
    std::memcpy(&idx_bits, blk + 4, 4);

    auto expand565 = [](uint16_t c, uint8_t rgb[3]) {
        const uint32_t r = (c >> 11) & 0x1Fu;
        const uint32_t g = (c >> 5) & 0x3Fu;
        const uint32_t b = c & 0x1Fu;
        rgb[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
        rgb[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
        rgb[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
    };

    uint8_t pal[4][4]{};
    expand565(c0, pal[0]);
    expand565(c1, pal[1]);
    pal[0][3] = 255;
    pal[1][3] = 255;

    if (c0 > c1 || keep_alpha) {
        for (int ch = 0; ch < 3; ++ch) {
            pal[2][ch] = static_cast<uint8_t>((2 * pal[0][ch] + pal[1][ch] + 1) / 3);
            pal[3][ch] = static_cast<uint8_t>((pal[0][ch] + 2 * pal[1][ch] + 1) / 3);
        }
        pal[2][3] = 255;
        pal[3][3] = 255;
    } else {
        for (int ch = 0; ch < 3; ++ch) {
            pal[2][ch] = static_cast<uint8_t>((pal[0][ch] + pal[1][ch]) / 2);
            pal[3][ch] = 0;
        }
        pal[2][3] = 255;
        pal[3][3] = 0;
    }

    for (int i = 0; i < 16; ++i) {
        const uint32_t idx = (idx_bits >> (i * 2)) & 3u;
        out_px[i][0] = pal[idx][0];
        out_px[i][1] = pal[idx][1];
        out_px[i][2] = pal[idx][2];
        out_px[i][3] = pal[idx][3];
    }
}

void DecodeBC4Channel(const uint8_t* blk, uint8_t out_vals[16], bool snorm) noexcept {
    uint64_t raw = 0;
    std::memcpy(&raw, blk, 8);
    const int a0_raw = snorm ? static_cast<int8_t>(blk[0]) : static_cast<int>(blk[0]);
    const int a1_raw = snorm ? static_cast<int8_t>(blk[1]) : static_cast<int>(blk[1]);

    int pal[8]{};
    pal[0] = a0_raw;
    pal[1] = a1_raw;
    if (a0_raw > a1_raw) {
        for (int i = 1; i <= 6; ++i) {
            pal[i + 1] = ((7 - i) * a0_raw + i * a1_raw) / 7;
        }
    } else {
        for (int i = 1; i <= 4; ++i) {
            pal[i + 1] = ((5 - i) * a0_raw + i * a1_raw) / 5;
        }
        pal[6] = snorm ? -127 : 0;
        pal[7] = snorm ? 127 : 255;
    }

    const uint64_t idx_bits = raw >> 16;
    for (int i = 0; i < 16; ++i) {
        const uint32_t idx = static_cast<uint32_t>((idx_bits >> (i * 3)) & 7ull);
        out_vals[i] = snorm
            ? ClampU8(pal[idx] + 128)
            : ClampU8(pal[idx]);
    }
}

// Khronos / DirectX BC7 standard tables
constexpr uint8_t kBC7Weights2[4]  = {0, 21, 43, 64};
constexpr uint8_t kBC7Weights3[8]  = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr uint8_t kBC7Weights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

constexpr uint8_t kBC7Partition2[64][16] = {
    {0,0,1,1,0,0,1,1,0,0,1,1,0,0,1,1},{0,0,0,1,0,0,0,1,0,0,0,1,0,0,0,1},{0,1,1,1,0,1,1,1,0,1,1,1,0,1,1,1},{0,0,0,1,0,0,1,1,0,0,1,1,0,1,1,1},
    {0,0,0,0,0,0,0,1,0,0,0,1,0,0,1,1},{0,0,1,1,0,1,1,1,0,1,1,1,1,1,1,1},{0,0,0,1,0,0,1,1,0,1,1,1,1,1,1,1},{0,0,0,0,0,0,0,1,0,0,1,1,0,1,1,1},
    {0,0,0,0,0,0,0,0,0,0,0,1,0,0,1,1},{0,0,1,1,0,1,1,1,1,1,1,1,1,1,1,1},{0,0,0,0,0,0,0,1,0,1,1,1,1,1,1,1},{0,0,0,0,0,0,0,0,0,0,0,1,0,1,1,1},
    {0,0,0,1,0,1,1,1,1,1,1,1,1,1,1,1},{0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1},{0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1},{0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1},
    {0,0,0,0,1,0,0,0,1,1,1,0,1,1,1,1},{0,1,1,1,0,0,0,1,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,1,0,0,0,1,1,1,0},{0,1,1,1,0,0,1,1,0,0,0,1,0,0,0,0},
    {0,0,1,1,0,0,0,1,0,0,0,0,0,0,0,0},{0,0,0,0,1,0,0,0,1,1,0,0,1,1,1,0},{0,0,0,0,0,0,0,0,1,0,0,0,1,1,0,0},{0,1,1,1,0,0,1,1,0,0,1,1,0,0,0,1},
    {0,0,1,1,0,0,0,1,0,0,0,1,0,0,0,0},{0,0,0,0,1,0,0,0,1,0,0,0,1,1,0,0},{0,1,1,0,0,1,1,0,0,1,1,0,0,1,1,0},{0,0,1,1,0,1,1,0,0,1,1,0,1,1,0,0},
    {0,0,0,1,0,1,1,1,1,1,1,0,1,0,0,0},{0,0,0,0,1,1,1,1,1,1,1,1,0,0,0,0},{0,1,1,1,0,0,0,1,1,0,0,0,1,1,1,0},{0,0,1,1,1,0,0,1,1,0,0,1,1,1,0,0},
    {0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1},{0,0,0,0,1,1,1,1,0,0,0,0,1,1,1,1},{0,1,0,1,1,0,1,0,0,1,0,1,1,0,1,0},{0,0,1,1,0,0,1,1,1,1,0,0,1,1,0,0},
    {0,0,1,1,1,1,0,0,0,0,1,1,1,1,0,0},{0,1,0,1,0,1,0,1,1,0,1,0,1,0,1,0},{0,1,1,0,1,0,0,1,0,1,1,0,1,0,0,1},{0,1,0,1,1,0,1,0,1,0,1,0,0,1,0,1},
    {0,1,1,1,0,0,1,1,1,1,0,0,1,1,1,0},{0,0,0,1,0,0,1,1,1,1,0,0,1,0,0,0},{0,0,1,1,0,0,1,0,0,1,0,0,1,1,0,0},{0,0,1,1,1,0,1,1,1,1,0,1,1,1,0,0},
    {0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0},{0,0,1,1,1,1,0,0,1,1,0,0,0,0,1,1},{0,1,1,0,0,1,1,0,1,0,0,1,1,0,0,1},{0,0,0,0,0,1,1,0,0,1,1,0,0,0,0,0},
    {0,1,0,0,1,1,1,0,0,1,0,0,0,0,0,0},{0,0,1,0,0,1,1,1,0,0,1,0,0,0,0,0},{0,0,0,0,0,0,1,0,0,1,1,1,0,0,1,0},{0,0,0,0,0,1,0,0,1,1,1,0,0,1,0,0},
    {0,1,1,0,1,1,0,0,1,0,0,1,0,0,1,1},{0,0,1,1,0,1,1,0,1,1,0,0,1,0,0,1},{0,1,1,0,0,0,1,1,1,0,0,1,1,1,0,0},{0,0,1,1,1,0,0,1,1,1,0,0,0,1,1,0},
    {0,1,1,0,1,1,0,0,1,1,0,0,1,0,0,1},{0,1,1,0,0,0,1,1,0,0,1,1,1,0,0,1},{0,1,1,1,1,1,1,0,1,0,0,0,0,0,0,1},{0,0,0,1,1,0,0,0,1,1,1,0,0,1,1,1},
    {0,0,0,0,1,1,1,1,0,0,1,1,0,0,1,1},{0,0,1,1,0,0,1,1,1,1,1,1,0,0,0,0},{0,0,1,0,0,0,1,0,1,1,1,0,1,1,1,0},{0,1,0,0,0,1,0,0,0,1,1,1,0,1,1,1}
};

constexpr uint8_t kBC7Partition3[64][16] = {
    {0,0,1,1,0,0,1,1,0,2,2,1,2,2,2,2},{0,0,0,1,0,0,1,1,2,2,1,1,2,2,2,1},{0,0,0,0,2,0,0,1,2,2,1,1,2,2,1,1},{0,2,2,2,0,0,2,2,0,0,1,1,0,1,1,1},
    {0,0,0,0,0,0,0,0,1,1,2,2,1,1,2,2},{0,0,1,1,0,0,1,1,0,0,2,2,0,0,2,2},{0,0,2,2,0,0,2,2,1,1,1,1,1,1,1,1},{0,0,1,1,0,0,1,1,2,2,1,1,2,2,1,1},
    {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2},{0,0,0,0,1,1,1,1,1,1,1,1,2,2,2,2},{0,0,0,0,1,1,1,1,2,2,2,2,2,2,2,2},{0,0,1,2,0,0,1,2,0,0,1,2,0,0,1,2},
    {0,1,1,2,0,1,1,2,0,1,1,2,0,1,1,2},{0,1,2,2,0,1,2,2,0,1,2,2,0,1,2,2},{0,0,1,1,0,1,1,2,1,1,2,2,1,2,2,2},{0,0,1,1,2,0,0,1,2,2,0,0,2,2,2,0},
    {0,0,0,1,0,0,1,1,0,1,1,2,1,1,2,2},{0,1,1,1,0,0,1,1,2,0,0,1,2,2,0,0},{0,0,0,0,1,1,2,2,1,1,2,2,1,1,2,2},{0,0,2,2,0,0,2,2,0,0,2,2,1,1,1,1},
    {0,1,1,1,0,1,1,1,0,2,2,2,0,2,2,2},{0,0,0,1,0,0,0,1,2,2,2,1,2,2,2,1},{0,0,0,0,0,0,1,1,0,1,2,2,0,1,2,2},{0,0,0,0,1,1,0,0,2,2,1,0,2,2,1,0},
    {0,1,2,2,0,1,2,2,0,0,1,1,0,0,0,0},{0,0,1,2,0,0,1,2,1,1,2,2,2,2,2,2},{0,1,1,0,1,2,2,1,1,2,2,1,0,1,1,0},{0,0,0,0,0,1,1,0,1,2,2,1,1,2,2,1},
    {0,0,2,2,1,1,0,2,1,1,0,2,0,0,2,2},{0,1,1,0,0,1,1,0,2,0,0,2,2,2,2,2},{0,0,1,1,0,1,2,2,0,1,2,2,0,0,1,1},{0,0,0,0,2,0,0,0,2,2,1,1,2,2,2,1},
    {0,0,0,0,0,0,0,2,1,1,2,2,1,2,2,2},{0,2,2,2,0,0,2,2,0,0,1,2,0,0,1,1},{0,0,1,1,0,0,1,2,0,0,2,2,0,2,2,2},{0,1,2,0,0,1,2,0,0,1,2,0,0,1,2,0},
    {0,0,0,0,1,1,1,1,2,2,2,2,0,0,0,0},{0,1,2,0,1,2,0,1,2,0,1,2,0,1,2,0},{0,1,2,0,2,0,1,2,1,2,0,1,0,1,2,0},{0,0,1,1,2,2,0,0,1,1,2,2,0,0,1,1},
    {0,0,1,1,1,1,2,2,2,2,0,0,0,0,1,1},{0,1,0,1,0,1,0,1,2,2,2,2,2,2,2,2},{0,0,0,0,0,0,0,0,2,1,2,1,2,1,2,1},{0,0,2,2,1,1,2,2,0,0,2,2,1,1,2,2},
    {0,0,2,2,0,0,1,1,0,0,2,2,0,0,1,1},{0,2,2,0,1,2,2,1,0,2,2,0,1,2,2,1},{0,1,0,1,2,2,2,2,2,2,2,2,0,1,0,1},{0,0,0,0,2,1,2,1,2,1,2,1,2,1,2,1},
    {0,1,0,1,0,1,0,1,0,1,0,1,2,2,2,2},{0,2,2,2,0,1,1,1,0,2,2,2,0,1,1,1},{0,0,0,2,1,1,1,2,0,0,0,2,1,1,1,2},{0,0,0,0,2,1,1,2,2,1,1,2,2,1,1,2},
    {0,2,2,2,0,1,1,1,0,1,1,1,0,2,2,2},{0,0,0,2,1,1,1,2,1,1,1,2,0,0,0,2},{0,1,1,0,0,1,1,0,0,1,1,0,2,2,2,2},{0,0,0,0,0,0,0,0,2,1,1,2,2,1,1,2},
    {0,1,1,0,0,1,1,0,2,2,2,2,2,2,2,2},{0,0,2,2,0,0,1,1,0,0,1,1,0,0,2,2},{0,0,2,2,1,1,2,2,1,1,2,2,0,0,2,2},{0,0,0,0,0,0,0,0,0,0,0,0,2,1,1,2},
    {0,0,0,2,0,0,0,1,0,0,0,2,0,0,0,1},{0,2,2,2,1,2,2,2,0,2,2,2,1,2,2,2},{0,1,0,1,2,2,2,2,2,2,2,2,2,2,2,2},{0,1,1,1,2,0,1,1,2,2,0,1,2,2,2,0}
};

constexpr uint8_t kBC7Anchor2[64] = {
    15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,2,8,2,2,8,8,15,2,8,2,2,8,8,2,2,
    15,15,6,8,2,8,15,15,2,8,2,2,2,15,15,6,6,2,6,8,15,15,2,2,15,15,15,15,15,2,2,15
};
constexpr uint8_t kBC7Anchor3_2[64] = {
    3,3,15,15,8,3,15,15,8,8,6,6,6,5,3,3,3,3,8,15,3,3,6,10,5,8,8,6,8,5,15,15,
    8,15,3,5,6,10,8,15,15,3,15,5,15,15,15,15,3,15,5,5,5,8,5,10,5,10,8,13,15,12,3,3
};
constexpr uint8_t kBC7Anchor3_3[64] = {
    15,8,8,3,15,15,3,8,15,15,15,15,15,15,15,8,15,8,15,3,15,8,15,8,3,15,6,10,15,15,10,8,
    15,3,15,10,10,8,9,10,6,15,8,15,3,6,6,8,15,3,15,15,15,15,15,15,15,15,15,15,3,15,15,8
};

struct BC7ModeInfo {
    uint8_t num_subsets;
    uint8_t part_bits;
    uint8_t rot_bits;
    uint8_t idx_sel_bits;
    uint8_t color_bits;
    uint8_t alpha_bits;
    uint8_t ep_pbits;    // 0: none, 1: unique per endpoint, 2: shared per subset
    uint8_t idx_bits;
    uint8_t idx2_bits;
};

constexpr BC7ModeInfo kBC7Modes[8] = {
    {3, 4, 0, 0, 4, 0, 1, 3, 0},
    {2, 6, 0, 0, 6, 0, 2, 3, 0},
    {3, 6, 0, 0, 5, 0, 0, 2, 0},
    {2, 6, 0, 0, 7, 0, 1, 2, 0},
    {1, 0, 2, 1, 5, 6, 0, 2, 3},
    {1, 0, 2, 0, 7, 8, 0, 2, 2},
    {1, 0, 0, 0, 7, 7, 1, 4, 0},
    {2, 6, 0, 0, 5, 5, 1, 2, 0},
};

void DecodeBC7Block(const uint8_t* blk, uint8_t out_px[16][4]) noexcept {
    BitReader128 br{};
    std::memcpy(&br.lo, blk + 0, 8);
    std::memcpy(&br.hi, blk + 8, 8);

    int mode = -1;
    for (int m = 0; m < 8; ++m) {
        if (br.Read(1)) {
            mode = m;
            break;
        }
    }
    if (mode < 0) {
        std::memset(out_px, 0, 64);
        return;
    }

    const BC7ModeInfo& mi = kBC7Modes[mode];
    const uint32_t part     = br.Read(mi.part_bits);
    const uint32_t rot      = br.Read(mi.rot_bits);
    const uint32_t idx_sel  = br.Read(mi.idx_sel_bits);
    const uint32_t num_eps  = static_cast<uint32_t>(mi.num_subsets) * 2u;

    uint32_t raw_r[6]{}, raw_g[6]{}, raw_b[6]{}, raw_a[6]{};
    for (uint32_t i = 0; i < num_eps; ++i) raw_r[i] = br.Read(mi.color_bits);
    for (uint32_t i = 0; i < num_eps; ++i) raw_g[i] = br.Read(mi.color_bits);
    for (uint32_t i = 0; i < num_eps; ++i) raw_b[i] = br.Read(mi.color_bits);
    if (mi.alpha_bits > 0) {
        for (uint32_t i = 0; i < num_eps; ++i) raw_a[i] = br.Read(mi.alpha_bits);
    }

    bool pbit[6]{};
    if (mi.ep_pbits == 1) {
        for (uint32_t i = 0; i < num_eps; ++i) pbit[i] = (br.Read(1) != 0);
    } else if (mi.ep_pbits == 2) {
        for (uint32_t s = 0; s < mi.num_subsets; ++s) {
            const bool p = (br.Read(1) != 0);
            pbit[s * 2 + 0] = p;
            pbit[s * 2 + 1] = p;
        }
    }

    uint8_t ep[6][4]{};
    const bool has_p = (mi.ep_pbits != 0);
    for (uint32_t i = 0; i < num_eps; ++i) {
        ep[i][0] = UnquantizeEndpoint(static_cast<int>(raw_r[i]), mi.color_bits, pbit[i], has_p);
        ep[i][1] = UnquantizeEndpoint(static_cast<int>(raw_g[i]), mi.color_bits, pbit[i], has_p);
        ep[i][2] = UnquantizeEndpoint(static_cast<int>(raw_b[i]), mi.color_bits, pbit[i], has_p);
        ep[i][3] = (mi.alpha_bits > 0)
            ? UnquantizeEndpoint(static_cast<int>(raw_a[i]), mi.alpha_bits, pbit[i], has_p)
            : 255u;
    }

    auto subset_of = [&](int p) -> uint8_t {
        if (mi.num_subsets == 1) return 0;
        if (mi.num_subsets == 2) return kBC7Partition2[part][p];
        return kBC7Partition3[part][p];
    };
    auto is_anchor = [&](int p) -> bool {
        if (p == 0) return true;
        if (mi.num_subsets == 2) return p == kBC7Anchor2[part];
        if (mi.num_subsets == 3) return p == kBC7Anchor3_2[part] || p == kBC7Anchor3_3[part];
        return false;
    };

    uint8_t idx0[16]{};
    uint8_t idx1[16]{};
    for (int p = 0; p < 16; ++p) {
        const uint32_t b = is_anchor(p) ? (mi.idx_bits - 1u) : mi.idx_bits;
        idx0[p] = static_cast<uint8_t>(br.Read(b));
    }
    if (mi.idx2_bits > 0) {
        for (int p = 0; p < 16; ++p) {
            const uint32_t b = is_anchor(p) ? (mi.idx2_bits - 1u) : mi.idx2_bits;
            idx1[p] = static_cast<uint8_t>(br.Read(b));
        }
    }

    auto weight_lut = [](uint32_t bits, uint32_t idx) -> uint8_t {
        if (bits == 2) return kBC7Weights2[idx];
        if (bits == 3) return kBC7Weights3[idx];
        return kBC7Weights4[idx];
    };

    for (int p = 0; p < 16; ++p) {
        const uint8_t ss = subset_of(p);
        const uint8_t* e0 = ep[ss * 2 + 0];
        const uint8_t* e1 = ep[ss * 2 + 1];

        uint8_t wc = 0, wa = 0;
        if (mi.idx2_bits == 0) {
            wc = wa = weight_lut(mi.idx_bits, idx0[p]);
        } else if (idx_sel == 0) {
            wc = weight_lut(mi.idx_bits, idx0[p]);
            wa = weight_lut(mi.idx2_bits, idx1[p]);
        } else {
            wc = weight_lut(mi.idx2_bits, idx1[p]);
            wa = weight_lut(mi.idx_bits, idx0[p]);
        }

        uint8_t px[4] = {
            InterpolateWeight(e0[0], e1[0], wc),
            InterpolateWeight(e0[1], e1[1], wc),
            InterpolateWeight(e0[2], e1[2], wc),
            InterpolateWeight(e0[3], e1[3], wa),
        };
        if (rot == 1) std::swap(px[0], px[3]);
        else if (rot == 2) std::swap(px[1], px[3]);
        else if (rot == 3) std::swap(px[2], px[3]);

        std::memcpy(out_px[p], px, 4);
    }
}

uint16_t PackRGB565(uint8_t r, uint8_t g, uint8_t b) noexcept {
    return static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

void EncodeBC7BlockFast(const uint8_t px[16][4], uint8_t* dst) noexcept {
    int mn[4]{255, 255, 255, 255}, mx[4]{0, 0, 0, 0};
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 4; ++c) {
            mn[c] = std::min<int>(mn[c], px[i][c]);
            mx[c] = std::max<int>(mx[c], px[i][c]);
        }
    }

    // Candidate 1: Mode 6 (1 subset, 7-bit RGBA + 1 p-bit/endpoint, shared 4-bit index)
    uint32_t m6_ep0[4]{
        static_cast<uint32_t>(mn[0] >> 1), static_cast<uint32_t>(mn[1] >> 1),
        static_cast<uint32_t>(mn[2] >> 1), static_cast<uint32_t>(mn[3] >> 1)
    };
    uint32_t m6_ep1[4]{
        static_cast<uint32_t>(mx[0] >> 1), static_cast<uint32_t>(mx[1] >> 1),
        static_cast<uint32_t>(mx[2] >> 1), static_cast<uint32_t>(mx[3] >> 1)
    };
    uint32_t m6_pp0 = static_cast<uint32_t>(mn[0] & 1);
    uint32_t m6_pp1 = static_cast<uint32_t>(mx[0] & 1);
    const int q0[4]{
        static_cast<int>((m6_ep0[0] << 1) | m6_pp0), static_cast<int>((m6_ep0[1] << 1) | m6_pp0),
        static_cast<int>((m6_ep0[2] << 1) | m6_pp0), static_cast<int>((m6_ep0[3] << 1) | m6_pp0)
    };
    const int q1[4]{
        static_cast<int>((m6_ep1[0] << 1) | m6_pp1), static_cast<int>((m6_ep1[1] << 1) | m6_pp1),
        static_cast<int>((m6_ep1[2] << 1) | m6_pp1), static_cast<int>((m6_ep1[3] << 1) | m6_pp1)
    };
    const int d6[4]{q1[0] - q0[0], q1[1] - q0[1], q1[2] - q0[2], q1[3] - q0[3]};
    const int len2_6 = d6[0] * d6[0] + d6[1] * d6[1] + d6[2] * d6[2] + d6[3] * d6[3];
    uint8_t idx6[16]{};
    uint64_t err6 = 0;
    if (len2_6 > 0) {
        const int half6 = len2_6 >> 1;
        for (int i = 0; i < 16; ++i) {
            const int dot = (static_cast<int>(px[i][0]) - q0[0]) * d6[0]
                          + (static_cast<int>(px[i][1]) - q0[1]) * d6[1]
                          + (static_cast<int>(px[i][2]) - q0[2]) * d6[2]
                          + (static_cast<int>(px[i][3]) - q0[3]) * d6[3];
            const int k = (dot <= 0) ? 0 : std::min(15, (dot * 15 + half6) / len2_6);
            idx6[i] = static_cast<uint8_t>(k);
            const int w = kBC7Weights4[k];
            for (int c = 0; c < 4; ++c) {
                const int pred = (q0[c] * (64 - w) + q1[c] * w + 32) >> 6;
                const int df = static_cast<int>(px[i][c]) - pred;
                err6 += static_cast<uint64_t>(df * df);
            }
        }
    }

    // Candidate 2 (whenever Alpha varies significantly or Mode 6 error is non-trivial):
    // Mode 5 (separate 7-bit RGB + 2-bit RGB idx and 8-bit Alpha + 2-bit Alpha idx)
    if (mn[3] < mx[3] && err6 > 256ull) {
        uint32_t c0[3]{
            static_cast<uint32_t>(std::min(127, (mn[0] + 1) >> 1)),
            static_cast<uint32_t>(std::min(127, (mn[1] + 1) >> 1)),
            static_cast<uint32_t>(std::min(127, (mn[2] + 1) >> 1))
        };
        uint32_t c1[3]{
            static_cast<uint32_t>(std::min(127, (mx[0] + 1) >> 1)),
            static_cast<uint32_t>(std::min(127, (mx[1] + 1) >> 1)),
            static_cast<uint32_t>(std::min(127, (mx[2] + 1) >> 1))
        };
        const int u0[3]{
            static_cast<int>((c0[0] << 1) | (c0[0] >> 6)),
            static_cast<int>((c0[1] << 1) | (c0[1] >> 6)),
            static_cast<int>((c0[2] << 1) | (c0[2] >> 6))
        };
        const int u1[3]{
            static_cast<int>((c1[0] << 1) | (c1[0] >> 6)),
            static_cast<int>((c1[1] << 1) | (c1[1] >> 6)),
            static_cast<int>((c1[2] << 1) | (c1[2] >> 6))
        };
        const int d3[3]{u1[0] - u0[0], u1[1] - u0[1], u1[2] - u0[2]};
        const int len2_3 = d3[0] * d3[0] + d3[1] * d3[1] + d3[2] * d3[2];

        uint32_t a0 = static_cast<uint32_t>(mn[3]);
        uint32_t a1 = static_cast<uint32_t>(mx[3]);
        const int da = static_cast<int>(a1) - static_cast<int>(a0);

        uint8_t idx_rgb[16]{};
        uint8_t idx_a[16]{};
        uint64_t err5 = 0;
        for (int i = 0; i < 16; ++i) {
            int kr = 0;
            if (len2_3 > 0) {
                const int dot = (static_cast<int>(px[i][0]) - u0[0]) * d3[0]
                              + (static_cast<int>(px[i][1]) - u0[1]) * d3[1]
                              + (static_cast<int>(px[i][2]) - u0[2]) * d3[2];
                kr = (dot <= 0) ? 0 : std::min(3, (dot * 3 + (len2_3 >> 1)) / len2_3);
            }
            idx_rgb[i] = static_cast<uint8_t>(kr);
            const int wr = kBC7Weights2[kr];
            for (int c = 0; c < 3; ++c) {
                const int pred = (u0[c] * (64 - wr) + u1[c] * wr + 32) >> 6;
                const int df = static_cast<int>(px[i][c]) - pred;
                err5 += static_cast<uint64_t>(df * df);
            }

            int ka = 0;
            if (da > 0) {
                ka = std::clamp(((static_cast<int>(px[i][3]) - static_cast<int>(a0)) * 3 + (da >> 1)) / da, 0, 3);
            }
            idx_a[i] = static_cast<uint8_t>(ka);
            const int wa = kBC7Weights2[ka];
            const int preda = (static_cast<int>(a0) * (64 - wa) + static_cast<int>(a1) * wa + 32) >> 6;
            const int dfa = static_cast<int>(px[i][3]) - preda;
            err5 += static_cast<uint64_t>(dfa * dfa);
        }

        if (err5 < err6) {
            if (idx_rgb[0] >= 2u) {
                std::swap(c0, c1);
                for (int i = 0; i < 16; ++i) idx_rgb[i] = static_cast<uint8_t>(3u - idx_rgb[i]);
            }
            if (idx_a[0] >= 2u) {
                std::swap(a0, a1);
                for (int i = 0; i < 16; ++i) idx_a[i] = static_cast<uint8_t>(3u - idx_a[i]);
            }
            uint64_t lo = 0, hi = 0;
            int pos = 0;
            auto put_bits = [&](uint64_t val, int nbits) noexcept {
                if (pos < 64) {
                    lo |= (val << pos);
                    if (pos + nbits > 64) {
                        hi |= (val >> (64 - pos));
                    }
                } else {
                    hi |= (val << (pos - 64));
                }
                pos += nbits;
            };
            put_bits(0x20ULL, 6); // Mode 5
            put_bits(0ULL, 2);    // rot = 0
            for (int c = 0; c < 3; ++c) { put_bits(c0[c], 7); put_bits(c1[c], 7); }
            put_bits(a0, 8);
            put_bits(a1, 8);
            put_bits(idx_rgb[0] & 1u, 1);
            for (int i = 1; i < 16; ++i) put_bits(idx_rgb[i] & 3u, 2);
            put_bits(idx_a[0] & 1u, 1);
            for (int i = 1; i < 16; ++i) put_bits(idx_a[i] & 3u, 2);
            std::memcpy(dst + 0, &lo, 8);
            std::memcpy(dst + 8, &hi, 8);
            return;
        }
    }

    if (idx6[0] >= 8u) {
        std::swap(m6_ep0, m6_ep1);
        std::swap(m6_pp0, m6_pp1);
        for (int i = 0; i < 16; ++i) idx6[i] = static_cast<uint8_t>(15u - idx6[i]);
    }

    uint64_t lo = 0x40ULL;
    lo |= (static_cast<uint64_t>(m6_ep0[0]) << 7)  | (static_cast<uint64_t>(m6_ep1[0]) << 14);
    lo |= (static_cast<uint64_t>(m6_ep0[1]) << 21) | (static_cast<uint64_t>(m6_ep1[1]) << 28);
    lo |= (static_cast<uint64_t>(m6_ep0[2]) << 35) | (static_cast<uint64_t>(m6_ep1[2]) << 42);
    lo |= (static_cast<uint64_t>(m6_ep0[3]) << 49) | (static_cast<uint64_t>(m6_ep1[3]) << 56);
    lo |= (static_cast<uint64_t>(m6_pp0) << 63);

    uint64_t hi = static_cast<uint64_t>(m6_pp1);
    hi |= (static_cast<uint64_t>(idx6[0] & 7u) << 1);
    for (int i = 1; i < 16; ++i) {
        hi |= (static_cast<uint64_t>(idx6[i] & 15u) << (4 + (i - 1) * 4));
    }
    std::memcpy(dst + 0, &lo, 8);
    std::memcpy(dst + 8, &hi, 8);
}

} // namespace

bool DecodeBCnToRGBA8(
    DXGI_FORMAT           fmt,
    uint32_t              width,
    uint32_t              height,
    const uint8_t*        src,
    uint32_t              src_bytes,
    std::vector<uint8_t>& out_rgba)
{
    if (!bcn::IsSupportedBCn(fmt) || !src || width == 0 || height == 0) return false;
    const uint32_t needed = bcn::SliceSize(fmt, width, height);
    if (needed == 0 || src_bytes < needed) return false;

    const uint32_t bx = bcn::BlockCountX(width);
    const uint32_t by = bcn::BlockCountY(height);
    const uint32_t block_bytes = bcn::BlockByteSize(fmt);
    const uint32_t base_fmt = static_cast<uint32_t>(bcn::ToTypeless(fmt));
    const bool bcn_snorm = (fmt == DXGI_FORMAT_BC4_SNORM || fmt == DXGI_FORMAT_BC5_SNORM);

    out_rgba.resize(static_cast<std::size_t>(width) * height * 4u);

    for (uint32_t y = 0; y < by; ++y) {
        for (uint32_t x = 0; x < bx; ++x) {
            const uint8_t* blk = src + (static_cast<std::size_t>(y) * bx + x) * block_bytes;
            uint8_t px[16][4]{};

            if (base_fmt == DXGI_FORMAT_BC1_TYPELESS) {
                DecodeBC1Block(blk, px, false);
            } else if (base_fmt == DXGI_FORMAT_BC2_TYPELESS) {
                uint64_t alpha_bits = 0;
                std::memcpy(&alpha_bits, blk, 8);
                DecodeBC1Block(blk + 8, px, true);
                for (int i = 0; i < 16; ++i) {
                    const uint32_t a4 = static_cast<uint32_t>((alpha_bits >> (i * 4)) & 0xFu);
                    px[i][3] = static_cast<uint8_t>((a4 << 4) | a4);
                }
            } else if (base_fmt == DXGI_FORMAT_BC3_TYPELESS) {
                uint8_t alpha[16]{};
                DecodeBC4Channel(blk, alpha, false);
                DecodeBC1Block(blk + 8, px, true);
                for (int i = 0; i < 16; ++i) px[i][3] = alpha[i];
            } else if (base_fmt == DXGI_FORMAT_BC4_TYPELESS) {
                uint8_t ch0[16]{};
                DecodeBC4Channel(blk, ch0, bcn_snorm);
                for (int i = 0; i < 16; ++i) {
                    px[i][0] = ch0[i];
                    px[i][1] = ch0[i];
                    px[i][2] = ch0[i];
                    px[i][3] = 255;
                }
            } else if (base_fmt == DXGI_FORMAT_BC5_TYPELESS) {
                uint8_t ch0[16]{}, ch1[16]{};
                DecodeBC4Channel(blk + 0, ch0, bcn_snorm);
                DecodeBC4Channel(blk + 8, ch1, bcn_snorm);
                for (int i = 0; i < 16; ++i) {
                    px[i][0] = ch0[i];
                    px[i][1] = ch1[i];
                    px[i][2] = 255;
                    px[i][3] = 255;
                }
            } else if (base_fmt == DXGI_FORMAT_BC7_TYPELESS) {
                DecodeBC7Block(blk, px);
            } else {
                return false;
            }

            for (uint32_t py = 0; py < 4u; ++py) {
                const uint32_t gy = y * 4u + py;
                if (gy >= height) break;
                for (uint32_t px_i = 0; px_i < 4u; ++px_i) {
                    const uint32_t gx = x * 4u + px_i;
                    if (gx >= width) break;
                    const std::size_t dst_off = (static_cast<std::size_t>(gy) * width + gx) * 4u;
                    std::memcpy(out_rgba.data() + dst_off, px[py * 4u + px_i], 4);
                }
            }
        }
    }
    return true;
}

bool EncodeRGBA8ToBCnCPU(
    DXGI_FORMAT           fmt,
    uint32_t              width,
    uint32_t              height,
    const uint8_t*        rgba,
    std::vector<uint8_t>& out_bcn)
{
    if (!bcn::IsSupportedBCn(fmt) || !rgba || width == 0 || height == 0) return false;
    const uint32_t bx = bcn::BlockCountX(width);
    const uint32_t by = bcn::BlockCountY(height);
    const uint32_t bsz = bcn::BlockByteSize(fmt);
    const DXGI_FORMAT base = bcn::ToTypeless(fmt);
    const bool snorm = (fmt == DXGI_FORMAT_BC4_SNORM || fmt == DXGI_FORMAT_BC5_SNORM);
    out_bcn.resize(static_cast<std::size_t>(bx) * by * bsz);

    auto encode_bc1 = [](const uint8_t px[16][4], uint8_t* dst) {
        uint8_t min_c[3]{255, 255, 255}, max_c[3]{0, 0, 0};
        for (int i = 0; i < 16; ++i) {
            for (int c = 0; c < 3; ++c) {
                min_c[c] = std::min(min_c[c], px[i][c]);
                max_c[c] = std::max(max_c[c], px[i][c]);
            }
        }
        uint16_t c0 = PackRGB565(max_c[0], max_c[1], max_c[2]);
        uint16_t c1 = PackRGB565(min_c[0], min_c[1], min_c[2]);
        if (c0 < c1) std::swap(c0, c1);
        uint32_t idx = 0;
        if (c0 != c1) {
            auto exp565 = [](uint16_t c, int o[3]) {
                const int r = (c >> 11) & 31;
                const int g = (c >> 5) & 63;
                const int b = c & 31;
                o[0] = (r << 3) | (r >> 2);
                o[1] = (g << 2) | (g >> 4);
                o[2] = (b << 3) | (b >> 2);
            };
            int p0[3]{}, p1[3]{};
            exp565(c0, p0);
            exp565(c1, p1);
            const int d0 = p1[0] - p0[0], d1 = p1[1] - p0[1], d2 = p1[2] - p0[2];
            const int len2 = d0 * d0 + d1 * d1 + d2 * d2;
            if (len2 > 0) {
                static constexpr uint32_t kBC1Code[4] = {0u, 2u, 3u, 1u};
                const int half = len2 >> 1;
                for (int i = 0; i < 16; ++i) {
                    const int dot = (static_cast<int>(px[i][0]) - p0[0]) * d0
                                  + (static_cast<int>(px[i][1]) - p0[1]) * d1
                                  + (static_cast<int>(px[i][2]) - p0[2]) * d2;
                    const int step = (dot <= 0) ? 0 : std::min(3, (dot * 3 + half) / len2);
                    idx |= (kBC1Code[step] << (i * 2));
                }
            }
        }
        std::memcpy(dst + 0, &c0, 2);
        std::memcpy(dst + 2, &c1, 2);
        std::memcpy(dst + 4, &idx, 4);
    };

    auto encode_bc4 = [snorm](const uint8_t vals[16], uint8_t* dst) {
        int mn = 255, mx = -255;
        for (int i = 0; i < 16; ++i) {
            const int v = snorm ? std::clamp(static_cast<int>(vals[i]) - 128, -127, 127)
                                : static_cast<int>(vals[i]);
            mn = std::min(mn, v);
            mx = std::max(mx, v);
        }
        dst[0] = static_cast<uint8_t>(mx);
        dst[1] = static_cast<uint8_t>(mn);
        uint64_t idx_bits = 0;
        const int span = mx - mn;
        if (span > 0) {
            const int half = span >> 1;
            static constexpr uint64_t kBC4Code[8] = {0ull, 2ull, 3ull, 4ull, 5ull, 6ull, 7ull, 1ull};
            for (int i = 0; i < 16; ++i) {
                const int v = snorm ? std::clamp(static_cast<int>(vals[i]) - 128, -127, 127)
                                    : static_cast<int>(vals[i]);
                const int step = std::clamp(((mx - v) * 7 + half) / span, 0, 7);
                idx_bits |= (kBC4Code[step] << (i * 3));
            }
        }
        for (int b = 0; b < 6; ++b) dst[2 + b] = static_cast<uint8_t>((idx_bits >> (b * 8)) & 0xFFu);
    };

    const uint32_t chunk_by = (by >= 64u) ? 16u : by;
    CpuParallelFor(by, chunk_by, 10u, [&](uint32_t y_beg, uint32_t y_end) {
        for (uint32_t y = y_beg; y < y_end; ++y) {
            for (uint32_t x = 0; x < bx; ++x) {
                uint8_t px[16][4]{};
                for (uint32_t py = 0; py < 4u; ++py) {
                    const uint32_t gy = std::min(y * 4u + py, height - 1u);
                    for (uint32_t px_i = 0; px_i < 4u; ++px_i) {
                        const uint32_t gx = std::min(x * 4u + px_i, width - 1u);
                        std::memcpy(px[py * 4u + px_i],
                                    rgba + (static_cast<std::size_t>(gy) * width + gx) * 4u, 4);
                    }
                }
                uint8_t* dst = out_bcn.data() + (static_cast<std::size_t>(y) * bx + x) * bsz;
                if (base == DXGI_FORMAT_BC1_TYPELESS) {
                    encode_bc1(px, dst);
                } else if (base == DXGI_FORMAT_BC2_TYPELESS) {
                    uint64_t alpha_bits = 0;
                    for (int i = 0; i < 16; ++i) {
                        const uint64_t a4 = std::min<uint64_t>(15ull, (static_cast<uint64_t>(px[i][3]) * 15ull + 127ull) / 255ull);
                        alpha_bits |= (a4 << (i * 4));
                    }
                    std::memcpy(dst + 0, &alpha_bits, 8);
                    encode_bc1(px, dst + 8);
                } else if (base == DXGI_FORMAT_BC3_TYPELESS) {
                    uint8_t a[16]{};
                    for (int i = 0; i < 16; ++i) a[i] = px[i][3];
                    encode_bc4(a, dst);
                    encode_bc1(px, dst + 8);
                } else if (base == DXGI_FORMAT_BC4_TYPELESS) {
                    uint8_t ch0[16]{};
                    for (int i = 0; i < 16; ++i) ch0[i] = px[i][0];
                    encode_bc4(ch0, dst);
                } else if (base == DXGI_FORMAT_BC5_TYPELESS) {
                    uint8_t ch0[16]{}, ch1[16]{};
                    for (int i = 0; i < 16; ++i) { ch0[i] = px[i][0]; ch1[i] = px[i][1]; }
                    encode_bc4(ch0, dst + 0);
                    encode_bc4(ch1, dst + 8);
                } else if (base == DXGI_FORMAT_BC7_TYPELESS) {
                    EncodeBC7BlockFast(px, dst);
                }
            }
        }
    });
    return true;
}

bool DownsampleBCnCPU(
    DXGI_FORMAT           fmt,
    uint32_t              src_w,
    uint32_t              src_h,
    uint32_t              low_w,
    uint32_t              low_h,
    uint32_t              div_shift,
    const uint8_t*        src_bcn,
    uint32_t              src_bytes,
    std::vector<uint8_t>& out_low_bcn,
    float*                out_cpu_ms)
{
    if (out_cpu_ms) *out_cpu_ms = 0.0f;
    if (!bcn::IsSupportedBCn(fmt) || !src_bcn) return false;
    if (div_shift != 1u && div_shift != 2u) return false;
    if (src_w < 8u || src_h < 8u || (src_w >> div_shift) != low_w || (src_h >> div_shift) != low_h)
        return false;
    if ((low_w & 3u) != 0u || (low_h & 3u) != 0u) return false;

    const uint32_t expected_src = bcn::SliceSize(fmt, src_w, src_h);
    const uint32_t expected_low = bcn::SliceSize(fmt, low_w, low_h);
    if (expected_src == 0u || expected_low == 0u || src_bytes < expected_src) return false;

    LARGE_INTEGER qpc_fq{}, qpc_t0{}, qpc_t1{};
    ::QueryPerformanceFrequency(&qpc_fq);
    ::QueryPerformanceCounter(&qpc_t0);

    out_low_bcn.resize(expected_low);

    const uint32_t bsz      = bcn::BlockByteSize(fmt);
    const DXGI_FORMAT base  = bcn::ToTypeless(fmt);
    const bool snorm        = (fmt == DXGI_FORMAT_BC4_SNORM || fmt == DXGI_FORMAT_BC5_SNORM);
    const uint32_t src_bx   = bcn::BlockCountX(src_w);
    const uint32_t out_bx   = bcn::BlockCountX(low_w);
    const uint32_t out_by   = bcn::BlockCountY(low_h);
    const uint32_t win      = (div_shift == 2u) ? 4u : 2u;

    auto decode_bc4_signed = [](const uint8_t* blk, int out_s[16]) noexcept {
        int e0 = static_cast<int8_t>(blk[0]);
        int e1 = static_cast<int8_t>(blk[1]);
        if (e0 < -127) e0 = -127;
        if (e1 < -127) e1 = -127;
        int pal[8]{e0, e1};
        if (e0 > e1) {
            for (int i = 1; i <= 6; ++i) pal[i + 1] = ((7 - i) * e0 + i * e1) / 7;
        } else {
            for (int i = 1; i <= 4; ++i) pal[i + 1] = ((5 - i) * e0 + i * e1) / 5;
            pal[6] = -127;
            pal[7] = 127;
        }
        uint64_t raw = 0;
        std::memcpy(&raw, blk, 8);
        const uint64_t idx_bits = raw >> 16;
        for (int i = 0; i < 16; ++i) {
            out_s[i] = pal[static_cast<uint32_t>((idx_bits >> (i * 3)) & 7ull)];
        }
    };

    auto encode_bc4_signed = [](const int vals[16], uint8_t* dst) noexcept {
        int mn = 127, mx = -127;
        for (int i = 0; i < 16; ++i) {
            const int v = std::clamp(vals[i], -127, 127);
            mn = std::min(mn, v);
            mx = std::max(mx, v);
        }
        dst[0] = static_cast<uint8_t>(static_cast<int8_t>(mx));
        dst[1] = static_cast<uint8_t>(static_cast<int8_t>(mn));
        uint64_t idx_bits = 0;
        const int span = mx - mn;
        if (span > 0) {
            const int half = span >> 1;
            static constexpr uint64_t kBC4Code[8] = {0ull, 2ull, 3ull, 4ull, 5ull, 6ull, 7ull, 1ull};
            for (int i = 0; i < 16; ++i) {
                const int v = std::clamp(vals[i], -127, 127);
                const int step = std::clamp(((mx - v) * 7 + half) / span, 0, 7);
                idx_bits |= (kBC4Code[step] << (i * 3));
            }
        }
        for (int b = 0; b < 6; ++b) dst[2 + b] = static_cast<uint8_t>((idx_bits >> (b * 8)) & 0xFFu);
    };

    auto encode_bc4_unorm = [](const uint8_t vals[16], uint8_t* dst) noexcept {
        int mn = 255, mx = 0;
        for (int i = 0; i < 16; ++i) {
            mn = std::min<int>(mn, vals[i]);
            mx = std::max<int>(mx, vals[i]);
        }
        dst[0] = static_cast<uint8_t>(mx);
        dst[1] = static_cast<uint8_t>(mn);
        uint64_t idx_bits = 0;
        const int span = mx - mn;
        if (span > 0) {
            const int half = span >> 1;
            static constexpr uint64_t kBC4Code[8] = {0ull, 2ull, 3ull, 4ull, 5ull, 6ull, 7ull, 1ull};
            for (int i = 0; i < 16; ++i) {
                const int step = std::clamp(((mx - static_cast<int>(vals[i])) * 7 + half) / span, 0, 7);
                idx_bits |= (kBC4Code[step] << (i * 3));
            }
        }
        for (int b = 0; b < 6; ++b) dst[2 + b] = static_cast<uint8_t>((idx_bits >> (b * 8)) & 0xFFu);
    };

    auto encode_bc1_fast = [](const uint8_t px[16][4], uint8_t* dst) noexcept {
        uint8_t min_c[3]{255, 255, 255}, max_c[3]{0, 0, 0};
        for (int i = 0; i < 16; ++i) {
            for (int c = 0; c < 3; ++c) {
                min_c[c] = std::min(min_c[c], px[i][c]);
                max_c[c] = std::max(max_c[c], px[i][c]);
            }
        }
        uint16_t c0 = PackRGB565(max_c[0], max_c[1], max_c[2]);
        uint16_t c1 = PackRGB565(min_c[0], min_c[1], min_c[2]);
        if (c0 < c1) std::swap(c0, c1);
        uint32_t idx = 0;
        if (c0 != c1) {
            const int p0[3]{
                static_cast<int>(((c0 >> 11) & 31) << 3 | ((c0 >> 11) & 31) >> 2),
                static_cast<int>(((c0 >> 5) & 63) << 2  | ((c0 >> 5) & 63) >> 4),
                static_cast<int>((c0 & 31) << 3         | (c0 & 31) >> 2)
            };
            const int p1[3]{
                static_cast<int>(((c1 >> 11) & 31) << 3 | ((c1 >> 11) & 31) >> 2),
                static_cast<int>(((c1 >> 5) & 63) << 2  | ((c1 >> 5) & 63) >> 4),
                static_cast<int>((c1 & 31) << 3         | (c1 & 31) >> 2)
            };
            const int d0 = p1[0] - p0[0], d1 = p1[1] - p0[1], d2 = p1[2] - p0[2];
            const int len2 = d0 * d0 + d1 * d1 + d2 * d2;
            if (len2 > 0) {
                static constexpr uint32_t kBC1Code[4] = {0u, 2u, 3u, 1u};
                const int half = len2 >> 1;
                for (int i = 0; i < 16; ++i) {
                    const int dot = (static_cast<int>(px[i][0]) - p0[0]) * d0
                                  + (static_cast<int>(px[i][1]) - p0[1]) * d1
                                  + (static_cast<int>(px[i][2]) - p0[2]) * d2;
                    const int step = (dot <= 0) ? 0 : std::min(3, (dot * 3 + half) / len2);
                    idx |= (kBC1Code[step] << (i * 2));
                }
            }
        }
        std::memcpy(dst + 0, &c0, 2);
        std::memcpy(dst + 2, &c1, 2);
        std::memcpy(dst + 4, &idx, 4);
    };

    static std::atomic<int> s_active_ds{0};
    struct DsScope {
        int concurrent = 1;
        DsScope() noexcept : concurrent(s_active_ds.fetch_add(1, std::memory_order_acq_rel) + 1) {}
        ~DsScope() noexcept { s_active_ds.fetch_sub(1, std::memory_order_release); }
    } ds_scope;

    // Avoid multiplying Win32 threadpool work items when DCS calls CreateTexture2D
    // concurrently from 8-16 background loader threads.
    const uint32_t workers = (ds_scope.concurrent <= 1) ? 4u : 1u;
    const uint32_t chunk_by = (out_by >= 64u) ? 16u : out_by;
    CpuParallelFor(out_by, chunk_by, workers, [&](uint32_t by_beg, uint32_t by_end) {
        const uint32_t sb_cols = (div_shift == 2u) ? 4u : 2u;
        for (uint32_t by_o = by_beg; by_o < by_end; ++by_o) {
            for (uint32_t bx_o = 0; bx_o < out_bx; ++bx_o) {
                uint8_t* dst_blk = out_low_bcn.data() + (static_cast<std::size_t>(by_o) * out_bx + bx_o) * bsz;

                if (base == DXGI_FORMAT_BC4_TYPELESS && snorm) {
                    int out_s[16]{};
                    for (uint32_t sy = 0; sy < sb_cols; ++sy) {
                        for (uint32_t sx = 0; sx < sb_cols; ++sx) {
                            const uint8_t* sb = src_bcn + (static_cast<std::size_t>(by_o * sb_cols + sy) * src_bx + (bx_o * sb_cols + sx)) * 8u;
                            int spx[16]{};
                            decode_bc4_signed(sb, spx);
                            if (div_shift == 2u) {
                                int sum = 0;
                                for (int k = 0; k < 16; ++k) sum += spx[k];
                                out_s[sy * 4u + sx] = (sum >= 0) ? ((sum + 8) / 16) : ((sum - 8) / 16);
                            } else {
                                for (uint32_t qy = 0; qy < 2u; ++qy) {
                                    for (uint32_t qx = 0; qx < 2u; ++qx) {
                                        const int s = spx[(qy * 2u) * 4u + (qx * 2u)]
                                                    + spx[(qy * 2u) * 4u + (qx * 2u + 1u)]
                                                    + spx[(qy * 2u + 1u) * 4u + (qx * 2u)]
                                                    + spx[(qy * 2u + 1u) * 4u + (qx * 2u + 1u)];
                                        out_s[(sy * 2u + qy) * 4u + (sx * 2u + qx)] = (s >= 0) ? ((s + 2) / 4) : ((s - 2) / 4);
                                    }
                                }
                            }
                        }
                    }
                    encode_bc4_signed(out_s, dst_blk);
                    continue;
                }

                if (base == DXGI_FORMAT_BC5_TYPELESS && snorm) {
                    int out_c0[16]{}, out_c1[16]{};
                    for (uint32_t sy = 0; sy < sb_cols; ++sy) {
                        for (uint32_t sx = 0; sx < sb_cols; ++sx) {
                            const uint8_t* sb = src_bcn + (static_cast<std::size_t>(by_o * sb_cols + sy) * src_bx + (bx_o * sb_cols + sx)) * 16u;
                            int s0[16]{}, s1[16]{};
                            decode_bc4_signed(sb + 0, s0);
                            decode_bc4_signed(sb + 8, s1);
                            if (div_shift == 2u) {
                                int sum0 = 0, sum1 = 0;
                                for (int k = 0; k < 16; ++k) { sum0 += s0[k]; sum1 += s1[k]; }
                                out_c0[sy * 4u + sx] = (sum0 >= 0) ? ((sum0 + 8) / 16) : ((sum0 - 8) / 16);
                                out_c1[sy * 4u + sx] = (sum1 >= 0) ? ((sum1 + 8) / 16) : ((sum1 - 8) / 16);
                            } else {
                                for (uint32_t qy = 0; qy < 2u; ++qy) {
                                    for (uint32_t qx = 0; qx < 2u; ++qx) {
                                        const int v0 = s0[(qy * 2u) * 4u + (qx * 2u)]
                                                     + s0[(qy * 2u) * 4u + (qx * 2u + 1u)]
                                                     + s0[(qy * 2u + 1u) * 4u + (qx * 2u)]
                                                     + s0[(qy * 2u + 1u) * 4u + (qx * 2u + 1u)];
                                        const int v1 = s1[(qy * 2u) * 4u + (qx * 2u)]
                                                     + s1[(qy * 2u) * 4u + (qx * 2u + 1u)]
                                                     + s1[(qy * 2u + 1u) * 4u + (qx * 2u)]
                                                     + s1[(qy * 2u + 1u) * 4u + (qx * 2u + 1u)];
                                        const uint32_t oid = (sy * 2u + qy) * 4u + (sx * 2u + qx);
                                        out_c0[oid] = (v0 >= 0) ? ((v0 + 2) / 4) : ((v0 - 2) / 4);
                                        out_c1[oid] = (v1 >= 0) ? ((v1 + 2) / 4) : ((v1 - 2) / 4);
                                    }
                                }
                            }
                        }
                    }
                    encode_bc4_signed(out_c0, dst_blk + 0);
                    encode_bc4_signed(out_c1, dst_blk + 8);
                    continue;
                }

                // Unsigned BC1 / BC2 / BC3 / BC4_UNORM / BC5_UNORM / BC7
                uint8_t out_px[16][4]{};
                for (uint32_t sy = 0; sy < sb_cols; ++sy) {
                    for (uint32_t sx = 0; sx < sb_cols; ++sx) {
                        const uint8_t* sb = src_bcn + (static_cast<std::size_t>(by_o * sb_cols + sy) * src_bx + (bx_o * sb_cols + sx)) * bsz;
                        uint8_t spx[16][4]{};
                        if (base == DXGI_FORMAT_BC1_TYPELESS) {
                            DecodeBC1Block(sb, spx, false);
                        } else if (base == DXGI_FORMAT_BC2_TYPELESS) {
                            uint64_t alpha_bits = 0;
                            std::memcpy(&alpha_bits, sb, 8);
                            DecodeBC1Block(sb + 8, spx, true);
                            for (int k = 0; k < 16; ++k) {
                                const uint32_t a4 = static_cast<uint32_t>((alpha_bits >> (k * 4)) & 0xFu);
                                spx[k][3] = static_cast<uint8_t>((a4 << 4) | a4);
                            }
                        } else if (base == DXGI_FORMAT_BC3_TYPELESS) {
                            uint8_t a[16]{};
                            DecodeBC4Channel(sb, a, false);
                            DecodeBC1Block(sb + 8, spx, true);
                            for (int k = 0; k < 16; ++k) spx[k][3] = a[k];
                        } else if (base == DXGI_FORMAT_BC4_TYPELESS) {
                            uint8_t c0[16]{};
                            DecodeBC4Channel(sb, c0, false);
                            for (int k = 0; k < 16; ++k) { spx[k][0] = c0[k]; spx[k][3] = 255u; }
                        } else if (base == DXGI_FORMAT_BC5_TYPELESS) {
                            uint8_t c0[16]{}, c1[16]{};
                            DecodeBC4Channel(sb + 0, c0, false);
                            DecodeBC4Channel(sb + 8, c1, false);
                            for (int k = 0; k < 16; ++k) { spx[k][0] = c0[k]; spx[k][1] = c1[k]; spx[k][3] = 255u; }
                        } else if (base == DXGI_FORMAT_BC7_TYPELESS) {
                            DecodeBC7Block(sb, spx);
                        }

                        if (div_shift == 2u) {
                            uint32_t sum[4]{};
                            for (int k = 0; k < 16; ++k) {
                                sum[0] += spx[k][0]; sum[1] += spx[k][1];
                                sum[2] += spx[k][2]; sum[3] += spx[k][3];
                            }
                            const uint32_t oid = sy * 4u + sx;
                            for (int c = 0; c < 4; ++c) out_px[oid][c] = static_cast<uint8_t>((sum[c] + 8u) >> 4u);
                        } else {
                            for (uint32_t qy = 0; qy < win; ++qy) {
                                for (uint32_t qx = 0; qx < win; ++qx) {
                                    uint32_t sum[4]{};
                                    for (uint32_t dy = 0; dy < 2u; ++dy) {
                                        for (uint32_t dx = 0; dx < 2u; ++dx) {
                                            const uint32_t pid = (qy * 2u + dy) * 4u + (qx * 2u + dx);
                                            for (int c = 0; c < 4; ++c) sum[c] += spx[pid][c];
                                        }
                                    }
                                    const uint32_t oid = (sy * 2u + qy) * 4u + (sx * 2u + qx);
                                    for (int c = 0; c < 4; ++c) out_px[oid][c] = static_cast<uint8_t>((sum[c] + 2u) >> 2u);
                                }
                            }
                        }
                    }
                }

                if (base == DXGI_FORMAT_BC1_TYPELESS) {
                    encode_bc1_fast(out_px, dst_blk);
                } else if (base == DXGI_FORMAT_BC2_TYPELESS) {
                    uint64_t alpha_bits = 0;
                    for (int i = 0; i < 16; ++i) {
                        const uint64_t a4 = std::min<uint64_t>(15ull, (static_cast<uint64_t>(out_px[i][3]) * 15ull + 127ull) / 255ull);
                        alpha_bits |= (a4 << (i * 4));
                    }
                    std::memcpy(dst_blk + 0, &alpha_bits, 8);
                    encode_bc1_fast(out_px, dst_blk + 8);
                } else if (base == DXGI_FORMAT_BC3_TYPELESS) {
                    uint8_t a[16]{};
                    for (int i = 0; i < 16; ++i) a[i] = out_px[i][3];
                    encode_bc4_unorm(a, dst_blk);
                    encode_bc1_fast(out_px, dst_blk + 8);
                } else if (base == DXGI_FORMAT_BC4_TYPELESS) {
                    uint8_t c0[16]{};
                    for (int i = 0; i < 16; ++i) c0[i] = out_px[i][0];
                    encode_bc4_unorm(c0, dst_blk);
                } else if (base == DXGI_FORMAT_BC5_TYPELESS) {
                    uint8_t c0[16]{}, c1[16]{};
                    for (int i = 0; i < 16; ++i) { c0[i] = out_px[i][0]; c1[i] = out_px[i][1]; }
                    encode_bc4_unorm(c0, dst_blk + 0);
                    encode_bc4_unorm(c1, dst_blk + 8);
                } else if (base == DXGI_FORMAT_BC7_TYPELESS) {
                    EncodeBC7BlockFast(out_px, dst_blk);
                }
            }
        }
    });

    if (out_cpu_ms) {
        ::QueryPerformanceCounter(&qpc_t1);
        *out_cpu_ms = (qpc_fq.QuadPart > 0)
            ? static_cast<float>(static_cast<double>(qpc_t1.QuadPart - qpc_t0.QuadPart) * 1000.0 / static_cast<double>(qpc_fq.QuadPart))
            : 0.0f;
    }
    return true;
}

} // namespace vstc
