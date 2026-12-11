#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Staging Texture Map/Unmap & Readback Shadow Tracker
// ═══════════════════════════════════════════════════════════════════
//
//  Solves the D3D11 Staging → CopySubresourceRegion interception traps:
//    1. Write-only staging textures (D3D11_CPU_ACCESS_WRITE without
//       CPU_ACCESS_READ) CANNOT be Map(READ)'d inside CopySubresourceRegion.
//       We intercept Map() + Unmap() on candidate staging/dynamic 2D
//       textures and snapshot the mapped CPU write into a shadow RAM cache
//       (using SSE4.1 _mm_stream_load_si128 when reading WC pages).
//    2. If CopySubresourceRegion copies from a GPU-only DEFAULT/IMMUTABLE
//       source (never Map()'d), we fall back to a reusable internal
//       CPU_ACCESS_READ readback staging texture on ImmediateContext.
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <d3d11.h>

namespace vstc {

struct SubresourceKey {
    ID3D11Resource* resource    = nullptr;
    UINT            subresource = 0;

    bool operator==(const SubresourceKey& o) const noexcept {
        return resource == o.resource && subresource == o.subresource;
    }
};

struct SubresourceKeyHash {
    std::size_t operator()(const SubresourceKey& k) const noexcept {
        auto h1 = reinterpret_cast<uintptr_t>(k.resource);
        return (h1 >> 4) ^ (static_cast<std::size_t>(k.subresource) * 0x9e3779b97f4a7c15ULL);
    }
};

struct ActiveMapping {
    void*       mapped_ptr = nullptr;
    UINT        row_pitch  = 0;
    uint32_t    width      = 0;
    uint32_t    height     = 0;
    DXGI_FORMAT format     = DXGI_FORMAT_UNKNOWN;
};

struct StagingShadowEntry {
    std::vector<uint8_t> compact_data;   // Pitch-compacted BCn bytes
    uint32_t             compact_pitch = 0;
    uint32_t             width         = 0;
    uint32_t             height        = 0;
    DXGI_FORMAT          format        = DXGI_FORMAT_UNKNOWN;
    uint64_t             frame_written = 0;
};

class StagingShadowTracker {
public:
    // Called from ContextProxy::Map when Map succeeds on a writeable candidate.
    void OnMapWrite(
        ID3D11Resource*                 res,
        UINT                            subresource,
        const D3D11_MAPPED_SUBRESOURCE& mapped,
        const D3D11_TEXTURE2D_DESC&     desc);

    // Called from ContextProxy::Unmap BEFORE forwarding real_->Unmap().
    // Captures mapped CPU bytes into `shadows_` with pitch padding stripped.
    void OnPreUnmap(ID3D11Resource* res, UINT subresource, uint64_t current_frame);

    // Copy shadow data out under lock in CopySubresourceRegion; returns false on miss.
    [[nodiscard]]
    bool TryCopyShadow(ID3D11Resource* res, UINT subresource, StagingShadowEntry& out) const;

    // Evict stale shadow entries after they are no longer needed (or when resource dies).
    void RemoveResource(ID3D11Resource* res);
    void PruneOlderThan(uint64_t min_frame);

    // Universal fallback when `src` is a DEFAULT/IMMUTABLE GPU resource:
    // uses a lazily-resized internal CPU_ACCESS_READ staging texture to readback.
    bool ReadbackFallback(
        ID3D11Device*        real_device,
        ID3D11DeviceContext* real_ctx,
        ID3D11Resource*      src,
        UINT                 src_sub,
        const D3D11_BOX*     src_box,
        DXGI_FORMAT          fmt,
        uint32_t             width,
        uint32_t             height,
        std::vector<uint8_t>& out_compact,
        uint32_t&            out_pitch);

    void Shutdown();
    ~StagingShadowTracker() { Shutdown(); }

private:
    mutable std::mutex mutex_;
    std::unordered_map<SubresourceKey, ActiveMapping,      SubresourceKeyHash> active_maps_;
    std::unordered_map<SubresourceKey, StagingShadowEntry, SubresourceKeyHash> shadows_;

    // Reusable internal readback staging texture (fallback only)
    ID3D11Texture2D* readback_tex_    = nullptr;
    DXGI_FORMAT      readback_fmt_    = DXGI_FORMAT_UNKNOWN;
    uint32_t         readback_width_  = 0;
    uint32_t         readback_height_ = 0;
};

} // namespace vstc
