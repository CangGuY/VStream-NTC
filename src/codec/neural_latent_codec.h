#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Neural Latent Micro-Network Cold Texture Codec
// ═══════════════════════════════════════════════════════════════════
//
//  Format VNL1 (stored LZ4-compressed inside `.ntcpak` cold entries):
//    - Header (`VnlGpuHeader`, 128 bytes): dimensions, offsets, learned
//      2-layer quantized INT8 MLP decoder weights (W1, b1, W2, b2).
//    - Per-16x16 tile (`VnlTileMeta`, 16 bytes): RGBA bias/scale & local
//      luma detail axis.
//    - (W/4 x H/4) INT8 4D latent feature grid (`uint32_t`): bilinearly
//      upsampled on GPU and transformed by the quantized MLP.
//    - (W/4 x H/4) block detail gain (`int8_t` packed as `uint32_t`).
//    - 2-bit per-pixel high-frequency residual (`uint32_t`, 16 px/word).
//
//  GPU HLSL Compute Shader (`DX12ComputeBackend`) and CPU reference
//  decoder execute the exact same fixed-point INT8 MLP arithmetic.
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <vector>

namespace vstc {

inline constexpr uint32_t kVnlMagic = 0x314C4E56u; // "VNL1"

#pragma pack(push, 4)
struct VnlGpuHeader {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint32_t tile_cols;
    uint32_t tile_rows;
    uint32_t latent_w;
    uint32_t latent_h;
    uint32_t tile_offset;      // Byte offset inside GPU latent blob
    uint32_t latent_offset;    // Byte offset to uint32_t[latent_w * latent_h]
    uint32_t gain_offset;      // Byte offset to uint32_t[(latent_w*latent_h + 3)/4]
    uint32_t residual_offset;  // Byte offset to uint32_t[(width*height + 15)/16]
    uint32_t total_gpu_bytes;

    // 2-layer quantized INT8 MLP decoder weights: input 4 -> hidden 8 (ReLU) -> out 4.
    // Q6 fixed point (1.0 == 64): out[c] = sum_h (W2[c][h] * max(0, sum_k(W1[h][k] * z[k]) + b1[h])) + b2[c].
    int32_t  w1_packed[8];     // Each row of 4 int8_t weights packed little-endian into 1 int32
    int32_t  b1[8];
    int32_t  w2_packed[8];     // Row 0..3 low/high halves: w2_packed[c*2 + 0/1] stores 4 int8 weights each
    int32_t  b2[4];
};

struct VnlTileMeta {
    uint8_t mean_rgba[4];
    uint8_t half_range[4];
    int8_t  detail_axis[4];
    uint8_t axis_gain;
    uint8_t res0;
    uint16_t flags;
};

struct VnlCompressedHeader {
    uint32_t magic;            // kVnlMagic
    uint32_t width;
    uint32_t height;
    uint32_t uncompressed_gpu_bytes;
    uint32_t compressed_bytes;
    uint32_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(VnlGpuHeader) == 160);
static_assert(sizeof(VnlTileMeta) == 16);
static_assert(sizeof(VnlCompressedHeader) == 24);

/// Offline neural compressor: decomposes RGBA8 into learned quantized MLP weights,
/// 4D latent grid, per-tile frame, and 2-bit fine residual, then LZ4-packs for `.ntcpak`.
bool CompressRGBA8ToNeuralLatent(
    uint32_t              width,
    uint32_t              height,
    const uint8_t*        rgba,
    std::vector<uint8_t>& out_payload);

/// Decompress `.ntcpak` cold entry into a contiguous 4-byte-aligned `VnlGpuHeader` GPU blob.
bool UnpackNeuralLatentToGpuBlob(
    const uint8_t*        payload,
    uint32_t              payload_size,
    std::vector<uint8_t>& out_gpu_blob,
    VnlGpuHeader&         out_header);

/// CPU fixed-point INT8 reference decoder matching the DX12 HLSL compute shader.
bool DecodeNeuralLatentGpuBlobCPU(
    const uint8_t*        gpu_blob,
    uint32_t              blob_size,
    std::vector<uint8_t>& out_rgba);

/// Multi-threaded AVX2-accelerated fixed-point INT8 VNL1 decoder (bit-exact with CPU reference).
bool DecodeNeuralLatentGpuBlobFast(
    const uint8_t*        gpu_blob,
    uint32_t              blob_size,
    std::vector<uint8_t>& out_rgba);

} // namespace vstc
