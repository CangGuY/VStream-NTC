#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Runtime Settings & Phase 2/3 Guardrail Constants
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <string>

#include "core/vstc_config.h"

namespace vstc {

namespace config {

// Phase 2 default dumper quota (2 GB strict cap).
inline constexpr uint64_t kDefaultDumpQuotaBytes = 2ull * 1024 * 1024 * 1024;
inline constexpr uint32_t kMaxPendingDumpBytes   = 128u * 1024 * 1024;

// Phase 3 GPU Compute worker pool & TDR guardrails.
inline constexpr uint32_t kGpuComputePoolBytes   = 24u * 1024 * 1024;   // <= 24 MB lazy slim DX12 pool
inline constexpr uint32_t kMaxFrameUploadBytes   = 16u * 1024 * 1024;   // 8-16 MB/frame budget cap
inline constexpr uint32_t kSliceUploadChunkBytes = 8u * 1024 * 1024;    // Optional chunk ceiling for >16MB slices
inline constexpr float    kMaxGpuCodecMs         = 2.5f;                // Pause enqueue when GPU codec exceeds 2.5 ms
inline constexpr float    kDx12SubmitTargetMs    = 1.5f;                // Per-submit target for DX12 strip batching
inline constexpr uint32_t kDx12IdleTrimFrames    = 300u;                // Auto-trim DX12 pool after 300 idle frames

} // namespace config

enum class BackendMode : uint8_t {
    Auto = 0,     // Default selected by benchmark policy (nodx12 vs slim dx12)
    NoDx12,       // CPU AVX2/SIMD multi-thread worker (0 DX12 memory)
    Dx12          // Slim <=24 MB lazy DX12 compute worker
};

enum class WriteBackChannelMode : uint8_t {
    Auto = 0,     // Probe SHARED_NTHANDLE per format; use Channel A when supported, else Channel B
    ForceChannelA,
    ForceChannelB // Pinned RAM + DX11 StagingPool
};

enum class PreferredColdCodec : uint8_t {
    Auto = 0,     // Honour per-entry codec inside .ntcpak; prefer GPU Neural / Official NTC
    ForceNeural,
    ForceLz4
};

struct RuntimeSettings {
    bool                 dump_enabled_at_start = false;
    std::wstring         dump_dir;              // Default: <dll_dir>\vstc_dump
    uint64_t             dump_quota_bytes      = config::kDefaultDumpQuotaBytes;

    std::wstring         pak_path;              // Default: <dll_dir>\vstream_assets.ntcpak
    std::wstring         libntc_path;           // Optional: <dll_dir>\libntc.dll

    BackendMode          backend_mode          = BackendMode::Auto;
    WriteBackChannelMode channel_mode          = WriteBackChannelMode::Auto;
    PreferredColdCodec   preferred_codec       = PreferredColdCodec::Auto;
    uint32_t             frame_budget_bytes    = 2u * 1024 * 1024; // VR-safe default (2 MB/frame); override via frame_budget_mb
    float                gpu_budget_ms         = 0.8f;             // VR-safe TDR guardrail (0.8 ms); override via gpu_budget_ms
    float                vram_high_watermark   = 0.68f;            // Start LRU eviction at 68% DXGI budget (leaves headroom for VR compositor)
    float                vram_low_watermark    = 0.55f;            // Stop LRU eviction & unlock upgrades at 55%
    float                vram_pause_watermark  = 0.63f;            // Pause new upgrades at 63%
    bool                 enable_gpu_backend    = true;
    bool                 manage_mip1           = true;
    bool                 manage_tex_arrays     = true;             // Static Mip 0 strip for DCS BCn Texture2DArray (ArraySize > 1)
    bool                 manage_rgba8          = true;             // Static Mip 0 strip for multi-mip RGBA8_UNORM textures
    bool                 vr_flush_tick         = true;             // Drive frame tick from immediate context in OpenXR VR when desktop Present pauses
    uint32_t             mip1_min_dim          = config::kDefaultMip1MinDim;
    uint32_t             max_promote_dim       = config::kDefaultMaxPromoteDim;
    uint64_t             lz4_ram_budget_bytes  = 2048ull * 1024 * 1024;
    bool                 pak_mmap              = false; // Default false in DCS: keep ~1.4MB index in RAM + positional ReadFile (0 GB MapViewOfFile)
    bool                 purge_terrain_cache   = true;  // Default true in DCS: FILE_FLAG_NO_BUFFERING open/close on Mods\terrains\*\*.surface5/.sup5/.ng5/.scn5 at Init
};

/// Load runtime configuration from `<dll_dir>\VStream-NTC.ini` overridden by
/// `VSTC_*` environment variables (`VSTC_DUMP`, `VSTC_DUMP_DIR`, `VSTC_DUMP_MAX_MB`,
/// `VSTC_PAK`, `VSTC_CHANNEL`, `VSTC_CODEC`, `VSTC_FRAME_BUDGET_MB`, `VSTC_GPU_BUDGET_MS`).
RuntimeSettings LoadRuntimeSettings();

/// Return directory containing this DLL (with trailing backslash).
std::wstring GetDllDirectory();

} // namespace vstc
