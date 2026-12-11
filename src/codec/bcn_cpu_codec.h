#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  CPU BC1 / BC2 / BC3 / BC4 / BC5 / BC7 Block Decoder & Helper
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <vector>

#include <dxgi.h>

namespace vstc {

/// Decode packed BC1..BC7 (including UNORM, SNORM, SRGB) mip bytes
/// to RGBA8 (`width * height * 4` bytes). For BC4_SNORM / BC5_SNORM, signed [-127..127] values
/// are biased by +128 into uint8 [0..255] so the neural/GPU pipeline stays uniform.
bool DecodeBCnToRGBA8(
    DXGI_FORMAT           fmt,
    uint32_t              width,
    uint32_t              height,
    const uint8_t*        src,
    uint32_t              src_bytes,
    std::vector<uint8_t>& out_rgba);

/// Fast CPU reference BC1/BC2/BC3/BC4/BC5/BC7 encoder (AVX2/O(1) multi-thread accelerated).
bool EncodeRGBA8ToBCnCPU(
    DXGI_FORMAT           fmt,
    uint32_t              width,
    uint32_t              height,
    const uint8_t*        rgba,
    std::vector<uint8_t>& out_bcn);

/// Fast multi-thread cache-local CPU BCn mip downsampler (2x2 when div_shift=1, 4x4 when div_shift=2).
/// Preserves signed [-127..+127] precision for BC4_SNORM / BC5_SNORM (e.g., fmt=84) without UNORM clamping.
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
    float*                out_cpu_ms = nullptr);

} // namespace vstc
