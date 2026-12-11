#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Memory-Mapped Cold Archive (.ntcpak) Format
// ═══════════════════════════════════════════════════════════════════
//
//  Binary file layout (all multi-byte integers little-endian):
//    [ NtcPakHeader (64 bytes) ]
//    [ NtcPakEntry[entry_count] ]   (sorted by fingerprint asc)
//    [ uint32_t hash_slots[hash_table_slots] ]  (open-addressing -> entry_idx or kEmptySlot)
//    [ 16-byte aligned compressed payload blobs... ]
//
//  Hash lookup via hash_slots is O(1) expected zero-allocation directly
//  over read-only MapViewOfFile memory.
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>

namespace vstc {

inline constexpr char     kNtcPakMagic[8]      = {'N', 'T', 'C', 'P', 'A', 'K', '0', '1'};
inline constexpr uint32_t kNtcPakVersion       = 1u;
inline constexpr uint32_t kNtcPakEmptySlot     = 0xFFFFFFFFu;
inline constexpr uint64_t kNtcPakPayloadAlign  = 16ull;

enum class ColdCodecId : uint16_t {
    None             = 0,
    Lz4RawBCn        = 1,  // CPU LZ4 compressed raw BCn Mip 0 bytes
    VstcNeuralLatent = 2,  // Multi-scale INT8 latent + per-tile neural decoder weights (GPU decode -> GPU BCn encode)
    NvidiaRtxNtc     = 3,  // Official NVIDIA RTX NTC binary stream (decoded via libntc DX12 Compute)
};

#pragma pack(push, 1)
struct NtcPakHeader {
    char     magic[8];
    uint32_t version;
    uint32_t header_size;
    uint32_t entry_count;
    uint32_t hash_table_slots;   // Power of 2 when entry_count > 0
    uint64_t entries_offset;
    uint64_t hash_table_offset;
    uint64_t data_offset;
    uint64_t total_file_size;
    uint16_t default_codec_id;
    uint16_t flags;
    uint32_t reserved0;
};

struct NtcPakEntry {
    uint64_t fingerprint;
    uint64_t payload_offset;       // Absolute file byte offset (16-byte aligned)
    uint32_t payload_size;         // Compressed payload byte length
    uint32_t unpacked_mip0_bytes;  // Target raw Mip 0 BCn byte count
    uint32_t width;
    uint32_t height;
    uint32_t dxgi_format;
    uint16_t mip_levels;
    uint16_t codec_id;             // ColdCodecId
    uint32_t codec_flags;
    uint32_t payload_xxh32;
    uint64_t hit_count_hint;
    uint64_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(NtcPakHeader) == 64);
static_assert(sizeof(NtcPakEntry) == 64);

/// 64-bit hash mixer for O(1) open-addressing probe inside MapViewOfFile.
inline uint64_t MixFingerprintSlot(uint64_t fp) noexcept {
    fp ^= fp >> 33;
    fp *= 0xff51afd7ed558ccdULL;
    fp ^= fp >> 33;
    return fp;
}

} // namespace vstc
