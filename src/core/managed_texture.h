#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Central managed-texture & SRV binding structures
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <d3d11.h>

#include "core/vstc_config.h"

namespace vstc {

struct ManagedTexture;
struct PinnedSlot;

// ── Texture residency states ──────────────────────────────────────
enum class TextureState : uint32_t {
    Cold_LowMip = 0,   // Only tex_low in VRAM; mip0 compressed in RAM
    Upgrading   = 1,   // Worker thread is decompressing/creating tex_full
    Hot_FullMip = 2,   // Full mip chain (tex_full) active on GPU
};

// ── LZ4-compressed Mip 0 cold storage ─────────────────────────────
struct CompressedMip0 {
    std::vector<uint8_t> data;                    // LZ4-compressed payload
    uint32_t             uncompressed_size = 0;   // Compact BCn byte count (no pitch padding)
    uint32_t             row_pitch         = 0;   // Compact BCn row pitch of mip 0
};

// ── Per-SRV binding record (supports single & multi-SRV textures) ─
//
//  Why separate from ManagedTexture?
//    1. Games frequently create BC7_TYPELESS textures and attach BOTH
//       a BC7_UNORM and a BC7_UNORM_SRGB SRV to the same texture.
//    2. Games routinely call pTexProxy->Release() immediately after
//       CreateShaderResourceView(), keeping ONLY the SRV alive.
//       Each SRVBinding holds an intrusive ref on ManagedTexture via
//       a SetPrivateDataInterface sentinel on `srv_low`.
//
struct SRVBinding {
    ManagedTexture*                        owner      = nullptr;
    ID3D11ShaderResourceView*              srv_low    = nullptr;
    std::atomic<ID3D11ShaderResourceView*> srv_full   {nullptr};
    std::atomic<ID3D11ShaderResourceView*> active_srv {nullptr};

    D3D11_SHADER_RESOURCE_VIEW_DESC        original_desc{};
    bool                                   has_desc   = false;
};

// ── The managed texture record ────────────────────────────────────
struct ManagedTexture {
    // ── Identity ──────────────────────────────────────────────────
    uint64_t fingerprint = 0;   // XXH3_64bits (mip1+mip2 data + desc meta)
    uint32_t id          = 0;   // Monotonic internal ID

    // ── Lifetime reference count (Texture2DProxy + live SRVs) ─────
    //  Starts at 1 for Texture2DProxy. Each SRVBinding sentinel adds 1.
    //  ManagedTexture & tex_low are only destroyed when ref_count == 0.
    std::atomic<uint32_t> ref_count{1};

    // ── Original texture description ──────────────────────────────
    D3D11_TEXTURE2D_DESC original_desc{};

    // ── GPU resources ─────────────────────────────────────────────
    //  tex_low:  Mip 1..N-1. Always resident while ref_count > 0.
    //  tex_full: Mip 0..N-1. Created by worker, deferred-released on evict.
    ID3D11Texture2D*              tex_low  = nullptr;
    std::atomic<ID3D11Texture2D*> tex_full {nullptr};

    // ── SRV bindings (cold-path guarded by srv_mutex) ─────────────
    std::mutex                               srv_mutex;
    std::vector<std::unique_ptr<SRVBinding>> srv_bindings;

    // ── LRU & state machine ───────────────────────────────────────
    std::atomic<uint64_t>     last_used_frame{0};
    std::atomic<uint64_t>     last_evicted_frame{0};
    std::atomic<uint64_t>     last_evicted_ms{0};
    std::atomic<uint64_t>     hit_count{0};
    std::atomic<TextureState> state{TextureState::Cold_LowMip};
    std::atomic<float>        min_lod{0.0f};

    // Set for static MipLevels==1 IMMUTABLE textures whose tex_low is a GPU-downsampled
    // half/quarter-res single-mip texture instead of Mip 1..N-1.
    bool                      is_downsampled_mip1 = false;
    // Set for permanent static Mip 0 stripped assets (Texture2DArray or multi-mip RGBA8):
    // kept at Mip 1..N-1 with zero LZ4 RAM cost and never promoted to Hot_FullMip.
    bool                      is_static_cold      = false;
    uint32_t                  low_width           = 0;
    uint32_t                  low_height          = 0;

    // Set once Mip 0 has been fully captured (at CreateTexture2D or via
    // UpdateSubresource / CopySubresourceRegion streaming), or matched in .ntcpak.
    std::atomic<bool>         mip0_ready{false};
    std::atomic<bool>         has_cold_pak{false};
    std::atomic<bool>         dumped_to_disk{false};

    [[nodiscard]] bool CanPromote() const noexcept {
        if (is_static_cold) return false;
        return mip0_ready.load(std::memory_order_acquire) ||
               has_cold_pak.load(std::memory_order_acquire);
    }

    // ── Deferred streaming upload tracking ────────────────────────
    //  Used when pInitialData == nullptr at CreateTexture2D time, or
    //  when Mip 0 / Mip 1..N arrive via partial CopySubresourceRegion tiles.
    std::mutex           stream_mutex;             // Guards mip0_accum/mip1_copy/mip2_copy
    uint32_t             mip_written_mask = 0;     // Bit `m` set when mip m is complete
    uint32_t             mip0_tiles_bytes = 0;     // Accumulated bytes for tiled Mip 0 uploads
    std::vector<uint8_t> mip0_accum;               // Temp buffer for tiled Mip 0 assembly
    std::vector<uint8_t> mip1_copy;                // Temp copy until fingerprint is ready
    std::vector<uint8_t> mip2_copy;                // Temp copy until fingerprint is ready

    // ── Cold storage ──────────────────────────────────────────────
    mutable std::mutex    mip0_mutex;
    CompressedMip0        mip0_cache;
    std::atomic<uint32_t> mip0_compressed_bytes{0};

    // ── Render-thread queue deduplication ─────────────────────────
    //  Atomic so Deferred Contexts or Immediate Context avoid double-enqueue.
    std::atomic<bool> upgrade_queued{false};
    std::atomic<bool> want_upgrade{false};  // Deferred-context cold-hit hint

    ManagedTexture() = default;
    ManagedTexture(const ManagedTexture&)            = delete;
    ManagedTexture& operator=(const ManagedTexture&) = delete;
    ManagedTexture(ManagedTexture&&)                 = delete;
    ManagedTexture& operator=(ManagedTexture&&)      = delete;
};

// ── Upgrade request (render thread → worker thread via SPSC ring) ─
struct UpgradeRequest {
    ManagedTexture* texture         = nullptr;
    uint64_t        frame_requested = 0;
};

// ── Completed upgrade (worker thread → render thread via SPSC ring)
//  Note: must remain trivially copyable for SPSCRing!
struct UpgradeResult {
    ManagedTexture*           texture         = nullptr;
    ID3D11Texture2D*          tex_full        = nullptr;
    PinnedSlot*               pinned_slot     = nullptr;
    uint8_t*                  heap_mip0       = nullptr;  // Used only when mip0 > kPinnedSlotBytes (e.g. 8K)
    uint32_t                  heap_mip0_bytes = 0;
    uint32_t                  view_count      = 0;
    SRVBinding*               bindings[config::kMaxViewsPerTexture]{};
    ID3D11ShaderResourceView* srv_fulls[config::kMaxViewsPerTexture]{};
    bool                      success           = false;
    bool                      used_channel_a    = false;
    uint64_t                  dx12_fence_val    = 0;
    float                     gpu_codec_ms      = 0.0f;
    float                     max_gpu_submit_ms = 0.0f;
    uint32_t                  mip0_bytes        = 0;
};

} // namespace vstc
