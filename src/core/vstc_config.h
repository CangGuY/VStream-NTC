#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Compile-time & tuneable configuration constants
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>

namespace vstc::config {

// ── Texture filtering criteria (CreateTexture2D gate) ─────────────
//    Allows rectangular cockpit/airframe/terrain BCn textures common in DCS
//    (e.g. 4096x1024, 2048x512, 1024x512) while skipping <=512x512 icons/decals.
inline constexpr uint32_t kMinManagedWidth      = 512;
inline constexpr uint32_t kMinManagedHeight     = 512;
inline constexpr uint32_t kMinManagedLongEdge   = 1024;
inline constexpr uint32_t kMinMipLevels         = 2;   // Need ≥2 so stripping Mip0 leaves ≥1
inline constexpr uint32_t kDefaultMip1MinDim    = 2048; // Default min max(W,H) for mips=1 management
inline constexpr uint32_t kRequiredArraySize    = 1;    // Required for dynamic Mip0 promotion / mip1
inline constexpr uint32_t kMaxManagedArraySize  = 256;  // Static Mip0 stripping for DCS Texture2DArray
inline constexpr uint32_t kRequiredSampleCount  = 1;    // No MSAA
inline constexpr uint32_t kVrPresentStallMs     = 250;  // Activate VR Flush/Context tick after 250ms without desktop Present
inline constexpr uint32_t kVrFallbackTickHz     = 60;   // Max VR fallback tick rate (Hz)

// ── VRAM watermark thresholds (fraction of adapter dedicated budget) ─
//    高水位 82% → 开始按 LRU 淘汰 Hot_FullMip → Cold_LowMip
//    低水位 72% → 淘汰停止
//    高于 78% 或处于高水位回落滞回期间时，暂停投递新的冷→热升阶任务避免抖动
inline constexpr float kVRAMHighWatermark              = 0.82f;
inline constexpr float kVRAMLowWatermark               = 0.72f;
inline constexpr float kVRAMUpgradePauseWatermark      = 0.78f;
inline constexpr uint32_t kVRAMPressureUnlockFrames    = 10;   // Consecutive frames below 72% before unlock
inline constexpr uint64_t kEvictionCooldownFrames      = 180;  // 180 frames (~3s at 60Hz) per-texture cooldown
inline constexpr uint64_t kEvictionCooldownMs          = 3000; // 3.0s minimum cooldown unless VRAM < 60%
inline constexpr float kEvictionCooldownBypassFraction = 0.60f;
inline constexpr uint64_t kGlobalEvictCooldownFrames   = 20;   // Minimum frames between global eviction scans
inline constexpr uint64_t kGlobalEvictCooldownMs       = 500;  // Minimum ms between global eviction scans
inline constexpr uint32_t kDxgiPostReleaseGraceFrames  = 5;    // Extra frames after Release() for DXGI stats to settle

// ── Per-frame upload budget ───────────────────────────────────────
//    At most 1 × 4K texture (16 MB BC7) OR 2 × 2K textures (8 MB BC7) per Present().
//    If a single frame's GPU copy time exceeds this, pause further dispatches.
inline constexpr uint32_t kMaxUploadBytesPerFrame  = 16u * 1024 * 1024; // 16 MB (1×4K BC7)
inline constexpr uint32_t kMaxUploadCountPerFrame  = 2;                 // Max 2×2K
inline constexpr float    kMaxUploadGpuTimeMs      = 2.5f;              // TDR guardrail

// ── Pinned RAM decode pool & GPU staging pool ─────────────────────
//    Pre-allocated fixed upper bound (64 MB each); never grows unboundedly.
inline constexpr uint32_t kPinnedPoolTotalBytes    = 64u * 1024 * 1024; // 64 MB
inline constexpr uint32_t kPinnedSlotBytes         = 16u * 1024 * 1024; // 16 MB (fits 4K BC7)
inline constexpr uint32_t kPinnedSlotCount         = kPinnedPoolTotalBytes / kPinnedSlotBytes;
inline constexpr uint32_t kStagingPoolTotalBytes   = 64u * 1024 * 1024; // 64 MB budget cap
inline constexpr uint32_t kMaxSingleMipSliceBytes  = 128u * 1024 * 1024; // Up to 8K×16K BC3 (128 MB) & 8K BC2/BC7 (64 MB)
inline constexpr uint64_t kDefaultLz4RamBudgetBytes = 2048ull * 1024 * 1024; // 2048 MB RAM cap for cold LZ4

// ── Deferred release ──────────────────────────────────────────────
//    tex_full / srv_full 降阶后推入延迟队列，等待至少 N 个 Present 后释放。
inline constexpr uint32_t kDeferredReleaseFrames   = 8;
inline constexpr uint32_t kDefaultMaxPromoteDim    = 4096;

// ── Lock-free upgrade request queue ───────────────────────────────
inline constexpr uint32_t kUpgradeQueueCapacity    = 256;   // Must be power-of-2
inline constexpr uint32_t kMaxViewsPerTexture      = 4;     // Inline SRV slots per UpgradeResult

// ── Lock-free SRV map ─────────────────────────────────────────────
inline constexpr uint32_t kSRVMapCapacity          = 65536; // Must be power-of-2 (~1 MB)
inline constexpr uint32_t kSRVMapMaxProbeLen       = 32;    // Bounded linear probing

// ── Worker thread ─────────────────────────────────────────────────
inline constexpr uint32_t kWorkerThreadCount    = 1;    // MVP: single decode worker

// ── Debug / telemetry ─────────────────────────────────────────────
inline constexpr bool     kEnableFileLog        = true;
inline constexpr bool     kEnableConsoleLog     = true;  // Prints to attached console (no AllocConsole popup in GUI)
inline constexpr uint32_t kLogFlushIntervalMs   = 1000;  // Every 1s in file telemetry

} // namespace vstc::config
