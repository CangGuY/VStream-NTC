#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Format-compatible Staging Texture Upload Pool
// ═══════════════════════════════════════════════════════════════════
//
//  D3D11 Spec Constraint:
//    CopySubresourceRegion requires source & destination textures to
//    share the SAME typeless format group (e.g., BC7_TYPELESS →
//    BC7_UNORM / BC7_UNORM_SRGB).  Copying from R8_TYPELESS to BC7
//    silently fails!
//
//  Design (render-thread only, bounded at 64 MB):
//    • Pool holds D3D11_USAGE_STAGING (CPU_ACCESS_WRITE) textures
//      keyed by (typeless_fmt, tier_width, tier_height).
//    • Pre-warms common 2K/4K slots on Init(), and creates missing
//      format/tier buckets lazily within the 64 MB budget cap (evicting
//      oldest retired slot via DeferredReleaseQueue if needed).
//    • Every slot tracks `last_submit_frame`: a slot CANNOT be Mapped
//      again until `current_frame - last_submit_frame >= 3`, preventing
//      CPU stall inside ImmediateContext->Map(D3D11_MAP_WRITE).
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <vector>

#include <d3d11.h>

#include "core/bcn_utils.h"
#include "core/vstc_config.h"
#include "core/vstc_log.h"
#include "manager/deferred_release.h"

namespace vstc {

class StagingPool {
public:
    struct Slot {
        ID3D11Texture2D* tex               = nullptr;
        DXGI_FORMAT      typeless_fmt      = DXGI_FORMAT_UNKNOWN;
        uint32_t         width             = 0;
        uint32_t         height            = 0;
        uint32_t         byte_size         = 0;
        uint64_t         last_submit_frame = 0;
        bool             ever_used         = false;
    };

    bool Init(ID3D11Device* device) {
        device_ = device;
        used_bytes_ = 0;

        VSTC_LOG("StagingPool", "Ready (lazy on-demand, %u MB cap)",
                 config::kStagingPoolTotalBytes / (1024 * 1024));
        return device_ != nullptr;
    }

    // Safely retire idle/completed staging slots through DeferredReleaseQueue.
    // Never synchronously Release() staging textures during pool trim/eviction.
    uint32_t Trim(uint64_t current_frame, uint64_t completed_gpu_frame, DeferredReleaseQueue& deferred) {
        uint32_t freed_bytes = 0;
        for (std::size_t i = slots_.size(); i > 0; --i) {
            Slot& s = slots_[i - 1u];
            const bool retired = !s.ever_used ||
                ((current_frame >= s.last_submit_frame) &&
                 (current_frame - s.last_submit_frame >= config::kDeferredReleaseFrames) &&
                 (completed_gpu_frame >= s.last_submit_frame));
            if (!retired) continue;

            freed_bytes += s.byte_size;
            used_bytes_ = (used_bytes_ >= s.byte_size) ? (used_bytes_ - s.byte_size) : 0;
            if (s.tex) {
                deferred.Enqueue(s.tex, current_frame);
                s.tex = nullptr;
            }
            slots_[i - 1u] = slots_.back();
            slots_.pop_back();
        }
        return freed_bytes;
    }

    uint32_t EvictAllRetired(uint64_t current_frame, uint64_t completed_gpu_frame, DeferredReleaseQueue& deferred) {
        return Trim(current_frame, completed_gpu_frame, deferred);
    }

    // ── Acquire a ready-to-Map staging slot on render thread ──────
    //  Matches `bcn::ToTypeless(fmt)` and dimensions >= (req_w, req_h).
    //  Returns nullptr if all matching slots are still in GPU flight (< 3 frames or fence pending).
    Slot* AcquireForRenderThread(
        DXGI_FORMAT           fmt,
        uint32_t              req_w,
        uint32_t              req_h,
        uint64_t              current_frame,
        uint64_t              completed_gpu_frame,
        DeferredReleaseQueue& deferred)
    {
        const DXGI_FORMAT typeless = bcn::ToTypeless(fmt);
        if (typeless == DXGI_FORMAT_UNKNOWN || !device_) return nullptr;

        // Round up to standard tier (2048 or 4096, or exact strip size for >4K slices)
        const uint32_t tier_w = (req_w <= 2048) ? 2048 : (req_w <= 4096 ? 4096 : req_w);
        const uint32_t tier_h = (req_w > 4096)
            ? std::max(4u, req_h)
            : ((req_h <= 2048) ? 2048 : (req_h <= 4096 ? 4096 : req_h));

        // 1. Search for an existing retired slot of matching format and sufficient size
        for (auto& s : slots_) {
            if (s.typeless_fmt == typeless && s.width >= req_w && s.height >= req_h) {
                const bool retired = !s.ever_used ||
                    ((current_frame >= s.last_submit_frame) &&
                     (current_frame - s.last_submit_frame >= config::kDeferredReleaseFrames) &&
                     (completed_gpu_frame >= s.last_submit_frame));
                if (retired) {
                    return &s;
                }
            }
        }

        // 2. Evict oldest retired slots if creating a new one would exceed 64 MB budget
        const uint32_t needed = bcn::SliceSize(typeless, tier_w, tier_h);
        if (needed > config::kStagingPoolTotalBytes) return nullptr;

        while (used_bytes_ + needed > config::kStagingPoolTotalBytes) {
            if (!EvictOldestRetiredSlot(current_frame, completed_gpu_frame, deferred))
                return nullptr;  // Budget full and all slots in-flight
        }

        return TryCreateSlot(typeless, tier_w, tier_h);
    }

    // ── Mark slot submitted after CopySubresourceRegion ───────────
    void MarkSubmitted(Slot* slot, uint64_t current_frame) noexcept {
        if (slot) {
            slot->last_submit_frame = current_frame;
            slot->ever_used         = true;
        }
    }

    void Shutdown() {
        for (auto& s : slots_) {
            if (s.tex) {
                s.tex->Release();
                s.tex = nullptr;
            }
        }
        slots_.clear();
        used_bytes_ = 0;
        device_     = nullptr;
    }

    ~StagingPool() { Shutdown(); }

    [[nodiscard]] uint32_t UsedBytes() const noexcept { return used_bytes_; }
    [[nodiscard]] std::size_t SlotCount() const noexcept { return slots_.size(); }

private:
    Slot* TryCreateSlot(DXGI_FORMAT typeless, uint32_t w, uint32_t h) {
        const uint32_t bytes = bcn::SliceSize(typeless, w, h);
        if (used_bytes_ + bytes > config::kStagingPoolTotalBytes)
            return nullptr;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width              = w;
        desc.Height             = h;
        desc.MipLevels          = 1;
        desc.ArraySize          = 1;
        desc.Format             = typeless;
        desc.SampleDesc.Count   = 1;
        desc.Usage              = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags     = D3D11_CPU_ACCESS_WRITE;

        ID3D11Texture2D* tex = nullptr;
        HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &tex);
        if (FAILED(hr) || !tex) {
            VSTC_WARN("StagingPool", "CreateTexture2D(%u×%u fmt=%d) failed hr=0x%08x",
                      w, h, static_cast<int>(typeless), hr);
            return nullptr;
        }

        slots_.push_back(Slot{tex, typeless, w, h, bytes, 0, false});
        used_bytes_ += bytes;
        return &slots_.back();
    }

    bool EvictOldestRetiredSlot(uint64_t current_frame, uint64_t completed_gpu_frame, DeferredReleaseQueue& deferred) {
        std::size_t best_idx = static_cast<std::size_t>(-1);
        uint64_t    oldest   = UINT64_MAX;

        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const auto& s = slots_[i];
            const bool retired = !s.ever_used ||
                ((current_frame >= s.last_submit_frame) &&
                 (current_frame - s.last_submit_frame >= config::kDeferredReleaseFrames) &&
                 (completed_gpu_frame >= s.last_submit_frame));
            if (retired && s.last_submit_frame < oldest) {
                oldest   = s.last_submit_frame;
                best_idx = i;
            }
        }
        if (best_idx == static_cast<std::size_t>(-1))
            return false;

        Slot victim = slots_[best_idx];
        slots_[best_idx] = slots_.back();
        slots_.pop_back();
        used_bytes_ = (used_bytes_ >= victim.byte_size) ? (used_bytes_ - victim.byte_size) : 0;

        if (victim.tex) {
            deferred.Enqueue(victim.tex, current_frame);
        }
        return true;
    }

    ID3D11Device*     device_     = nullptr;
    std::vector<Slot> slots_;
    uint32_t          used_bytes_ = 0;
};

} // namespace vstc
