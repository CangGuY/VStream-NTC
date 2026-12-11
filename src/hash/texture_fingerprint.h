#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  XXH3-based texture asset fingerprinting
// ═══════════════════════════════════════════════════════════════════
//
//  A fingerprint uniquely identifies a texture asset across sessions.
//  It is computed from:
//    1. Mip 1 pixel data  (the highest-res mip we always keep)
//    2. Mip 2 pixel data  (secondary confirmation)
//    3. Texture metadata   (Width, Height, Format, MipLevels)
//
//  Using mip 1 + 2 instead of mip 0 means we can compute the
//  fingerprint even in cold state (mip 0 is not resident).
//
//  The same fingerprint will later serve as the lookup key into the
//  NTC .ntcpak cold-library index (Phase 3).
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <cstring>

#include <d3d11.h>
#include <dxgiformat.h>

// Expose XXH3_state_t definition for stack-allocated incremental hashing.
#ifndef XXH_STATIC_LINKING_ONLY
#define XXH_STATIC_LINKING_ONLY
#endif
#include <xxhash.h>

#include "core/bcn_utils.h"

namespace vstc {

namespace detail {

inline void UpdateHashCompactedRows(
    XXH3_state_t* state,
    DXGI_FORMAT   fmt,
    uint32_t      mip_w,
    uint32_t      mip_h,
    const void*   data,
    uint32_t      row_pitch) noexcept
{
    if (!state || !data) return;
    const uint32_t row_bytes = bcn::RowPitch(fmt, mip_w);
    const uint32_t rows      = bcn::BlockCountY(mip_h);
    if (row_bytes == 0 || rows == 0) return;

    const uint32_t src_pitch = (row_pitch >= row_bytes) ? row_pitch : row_bytes;
    const auto*    bytes     = static_cast<const uint8_t*>(data);
    if (src_pitch == row_bytes) {
        XXH3_64bits_update(state, bytes, static_cast<std::size_t>(row_bytes) * rows);
    } else {
        for (uint32_t r = 0; r < rows; ++r) {
            XXH3_64bits_update(state, bytes + static_cast<std::size_t>(r) * src_pitch, row_bytes);
        }
    }
}

inline void ResetAndHashMetaBlock(
    XXH3_state_t*               state,
    const D3D11_TEXTURE2D_DESC& desc) noexcept
{
    struct alignas(4) MetaBlock {
        uint32_t width;
        uint32_t height;
        uint32_t array_size;
        uint32_t format;
        uint32_t mip_levels;
    };
    const DXGI_FORMAT norm_fmt = bcn::NormalizeFormatFamily(desc.Format);
    const MetaBlock meta{
        desc.Width,
        desc.Height,
        desc.ArraySize,
        static_cast<uint32_t>(norm_fmt != DXGI_FORMAT_UNKNOWN ? norm_fmt : desc.Format),
        desc.MipLevels
    };
    XXH3_64bits_reset(state);
    XXH3_64bits_update(state, &meta, sizeof(meta));
}

} // namespace detail

// ── Compute fingerprint from tightly-packed mip data + normalized metadata ─
inline uint64_t ComputeTextureFingerprint(
    const D3D11_TEXTURE2D_DESC& desc,
    const void* mip1_data, uint32_t mip1_size,
    const void* mip2_data, uint32_t mip2_size) noexcept
{
    XXH3_state_t state;
    detail::ResetAndHashMetaBlock(&state, desc);

    const uint32_t w1 = bcn::MipWidth(desc.Width, 1);
    const uint32_t h1 = bcn::MipHeight(desc.Height, 1);
    const uint32_t s1 = bcn::SliceSize(desc.Format, w1, h1);
    if (mip1_data && mip1_size > 0) {
        if (s1 > 0 && mip1_size >= s1) {
            detail::UpdateHashCompactedRows(&state, desc.Format, w1, h1, mip1_data, bcn::RowPitch(desc.Format, w1));
        } else {
            XXH3_64bits_update(&state, mip1_data, mip1_size);
        }
    }

    const uint32_t w2 = bcn::MipWidth(desc.Width, 2);
    const uint32_t h2 = bcn::MipHeight(desc.Height, 2);
    const uint32_t s2 = bcn::SliceSize(desc.Format, w2, h2);
    if (desc.MipLevels >= 3u && mip2_data && mip2_size > 0) {
        if (s2 > 0 && mip2_size >= s2) {
            detail::UpdateHashCompactedRows(&state, desc.Format, w2, h2, mip2_data, bcn::RowPitch(desc.Format, w2));
        } else {
            XXH3_64bits_update(&state, mip2_data, mip2_size);
        }
    }

    return XXH3_64bits_digest(&state);
}

// ── Shared runtime & offline fingerprint with explicit RowPitch stripping ─
//  Identical to ComputeTextureFingerprint for tightly-packed buffers, while
//  allowing runtime D3D11_SUBRESOURCE_DATA::SysMemPitch or padded buffers to
//  be hashed row-by-row cleanly without intermediate allocation copies.
inline uint64_t ComputeTextureFingerprintWithPitch(
    const D3D11_TEXTURE2D_DESC& desc,
    const void* mip1_data, uint32_t mip1_row_pitch,
    const void* mip2_data, uint32_t mip2_row_pitch) noexcept
{
    XXH3_state_t state;
    detail::ResetAndHashMetaBlock(&state, desc);

    if (mip1_data) {
        detail::UpdateHashCompactedRows(
            &state, desc.Format,
            bcn::MipWidth(desc.Width, 1), bcn::MipHeight(desc.Height, 1),
            mip1_data, mip1_row_pitch);
    }
    if (desc.MipLevels >= 3u && mip2_data) {
        detail::UpdateHashCompactedRows(
            &state, desc.Format,
            bcn::MipWidth(desc.Width, 2), bcn::MipHeight(desc.Height, 2),
            mip2_data, mip2_row_pitch);
    }

    return XXH3_64bits_digest(&state);
}

// ── Fingerprint for MipLevels == 1 static textures (meta + compacted Mip 0) ─
inline uint64_t ComputeMip1TextureFingerprint(
    const D3D11_TEXTURE2D_DESC& desc,
    const void* mip0_compact, uint32_t mip0_bytes) noexcept
{
    XXH3_state_t state;
    detail::ResetAndHashMetaBlock(&state, desc);
    if (mip0_compact && mip0_bytes > 0) {
        XXH3_64bits_update(&state, mip0_compact, mip0_bytes);
    }
    return XXH3_64bits_digest(&state);
}

} // namespace vstc
