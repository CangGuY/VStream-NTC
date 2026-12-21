#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  BCn compressed texture format utilities
// ═══════════════════════════════════════════════════════════════════
#include <algorithm>
#include <cstdint>
#include <dxgiformat.h>

namespace vstc::bcn {

// ── Per-block byte size ───────────────────────────────────────────
//  BC1, BC4 = 8 bytes/block;  BC2, BC3, BC5, BC7 = 16 bytes/block.
//  Includes _TYPELESS variants because DX11 engines commonly create
//  BCx_TYPELESS textures and bind UNORM / UNORM_SRGB SRVs.
inline constexpr uint32_t BlockByteSize(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:       return 8;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:  return 16;
        default:                          return 0;  // Not a supported BCn format
    }
}

// ── Map concrete BCn format to its TYPELESS parent for staging ────
//  D3D11 CopySubresourceRegion requires source & destination to be in
//  the same typeless format group.
inline constexpr DXGI_FORMAT ToTypeless(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:  return DXGI_FORMAT_BC1_TYPELESS;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:  return DXGI_FORMAT_BC2_TYPELESS;
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:  return DXGI_FORMAT_BC3_TYPELESS;
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:       return DXGI_FORMAT_BC4_TYPELESS;
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:       return DXGI_FORMAT_BC5_TYPELESS;
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:  return DXGI_FORMAT_BC7_TYPELESS;
        default:                          return DXGI_FORMAT_UNKNOWN;
    }
}

/// Canonical BCn family format ignoring _UNORM / _UNORM_SRGB / _SNORM / _TYPELESS differences.
inline constexpr DXGI_FORMAT NormalizeFormatFamily(DXGI_FORMAT fmt) noexcept {
    return ToTypeless(fmt);
}

inline uint32_t BlockCountX(uint32_t width) noexcept {
    return std::max(1u, (width + 3u) / 4u);
}

inline uint32_t BlockCountY(uint32_t height) noexcept {
    return std::max(1u, (height + 3u) / 4u);
}

// ── Is this a BCn format we manage? ───────────────────────────────
inline constexpr bool IsSupportedBCn(DXGI_FORMAT fmt) noexcept {
    return BlockByteSize(fmt) > 0;
}

// ── Uncompressed RGBA8 formats supported for static Mip 0 stripping ─
inline constexpr bool IsSupportedStaticRGBA8(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return true;
        default:
            return false;
    }
}

// ── Row pitch in bytes for a BCn-compressed mip (or RGBA8) ────────
//  BCn: row_pitch = ceil(width / 4) * block_byte_size
//  RGBA8: row_pitch = width * 4
inline uint32_t RowPitch(DXGI_FORMAT fmt, uint32_t width) noexcept {
    if (IsSupportedStaticRGBA8(fmt)) {
        return std::max(1u, width) * 4u;
    }
    const uint32_t blocks_x = std::max(1u, (width + 3u) / 4u);
    return blocks_x * BlockByteSize(fmt);
}

// ── Total byte size of a single mip slice (BCn or static RGBA8) ───
inline uint32_t SliceSize(DXGI_FORMAT fmt, uint32_t width, uint32_t height) noexcept {
    if (IsSupportedStaticRGBA8(fmt)) {
        return std::max(1u, width) * std::max(1u, height) * 4u;
    }
    const uint32_t blocks_x = std::max(1u, (width + 3u) / 4u);
    const uint32_t blocks_y = std::max(1u, (height + 3u) / 4u);
    return blocks_x * blocks_y * BlockByteSize(fmt);
}

// ── Mip dimension at level `mip` ──────────────────────────────────
inline uint32_t MipWidth(uint32_t base_width, uint32_t mip) noexcept {
    return std::max(1u, base_width >> mip);
}
inline uint32_t MipHeight(uint32_t base_height, uint32_t mip) noexcept {
    return std::max(1u, base_height >> mip);
}

// ── Total byte size of the full mip chain (mip 0 .. mip N-1) ─────
inline uint64_t TotalMipChainSize64(DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t mip_count) noexcept {
    uint64_t total = 0;
    for (uint32_t m = 0; m < mip_count; ++m)
        total += SliceSize(fmt, MipWidth(w, m), MipHeight(h, m));
    return total;
}

inline uint32_t TotalMipChainSize(DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t mip_count) noexcept {
    return static_cast<uint32_t>(TotalMipChainSize64(fmt, w, h, mip_count));
}

} // namespace vstc::bcn
