#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Central texture registry
// ═══════════════════════════════════════════════════════════════════
//
//  Owns all ManagedTexture records and provides O(1) lookups by:
//    • Wrapper pointer (Texture2DProxy*)  → ManagedTexture*
//    • Real tex_low pointer               → ManagedTexture*
//    • Fingerprint (XXH3_64bits)          → ManagedTexture*
//
//  Thread safety:
//    • Registration / unregistration happens on the render thread
//      during CreateTexture2D / Release.
//    • Wrapper and real-pointer lookups may happen on any thread
//      (Context proxy intercepts CopySubresourceRegion, etc.).
//    • Uses std::shared_mutex: writes are rare (texture creation),
//      reads are on the warm-but-not-hot path (copy interception).
//    • The truly hot path (PSSetShaderResources) uses SRVMap instead.
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include <d3d11.h>

#include "core/managed_texture.h"

namespace vstc {

class TextureRegistry {
public:
    // ── Lifecycle ─────────────────────────────────────────────────

    // Transfer ownership of a fully-initialised ManagedTexture.
    // `wrapper` is the Texture2DProxy pointer the game holds.
    // `real_low` is the actual tex_low created by the real device.
    ManagedTexture* Register(
        std::unique_ptr<ManagedTexture> tex,
        ID3D11Texture2D* wrapper,
        ID3D11Texture2D* real_low)
    {
        std::unique_lock lock(mutex_);
        auto* ptr = tex.get();
        wrapper_map_[wrapper]   = ptr;
        real_map_[real_low]     = ptr;
        if (ptr->fingerprint != 0) {
            fingerprint_map_[ptr->fingerprint] = ptr;
        }
        all_textures_.push_back(std::move(tex));
        return ptr;
    }

    void UpdateFingerprint(ManagedTexture* tex, uint64_t fp) {
        if (!tex || fp == 0) return;
        std::unique_lock lock(mutex_);
        fingerprint_map_[fp] = tex;
    }

    void Unregister(ID3D11Texture2D* wrapper) {
        std::unique_lock lock(mutex_);
        auto it = wrapper_map_.find(wrapper);
        if (it == wrapper_map_.end()) return;
        wrapper_map_.erase(it);
    }

    // Called when ManagedTexture::ref_count hits 0 during normal runtime:
    // removes live index pointers immediately and defers freeing ManagedTexture
    // (+ its SRVBinding objects) by kDeferredReleaseFrames so concurrent Deferred
    // Context binds cannot UAF in-flight descriptors.
    void RetireManaged(ManagedTexture* tex, uint64_t retire_frame) {
        if (!tex) return;
        std::unique_lock lock(mutex_);
        real_map_.erase(tex->tex_low);
        fingerprint_map_.erase(tex->fingerprint);

        for (std::size_t i = 0; i < all_textures_.size(); ++i) {
            if (all_textures_[i].get() == tex) {
                retired_textures_.push_back({std::move(all_textures_[i]), retire_frame});
                std::swap(all_textures_[i], all_textures_.back());
                all_textures_.pop_back();
                break;
            }
        }
    }

    void TickDeferredDeletes(uint64_t current_frame) {
        std::vector<std::unique_ptr<ManagedTexture>> to_free;
        {
            std::unique_lock lock(mutex_);
            for (std::size_t i = retired_textures_.size(); i-- > 0; ) {
                auto& r = retired_textures_[i];
                if (current_frame >= r.retire_frame &&
                    (current_frame - r.retire_frame >= config::kDeferredReleaseFrames))
                {
                    to_free.push_back(std::move(r.tex));
                    r = std::move(retired_textures_.back());
                    retired_textures_.pop_back();
                }
            }
        }
        // Destroy ManagedTexture + SRVBindings outside lock
    }

    // Immediate destruction (used during shutdown or forced cleanup after Flush()).
    void DestroyManaged(ManagedTexture* tex) {
        if (!tex) return;
        std::unique_ptr<ManagedTexture> dead;
        {
            std::unique_lock lock(mutex_);
            real_map_.erase(tex->tex_low);
            fingerprint_map_.erase(tex->fingerprint);

            for (std::size_t i = 0; i < all_textures_.size(); ++i) {
                if (all_textures_[i].get() == tex) {
                    dead = std::move(all_textures_[i]);
                    std::swap(all_textures_[i], all_textures_.back());
                    all_textures_.pop_back();
                    break;
                }
            }
        }
    }

    // ── Lookups ───────────────────────────────────────────────────

    // By wrapper pointer (Texture2DProxy*).  Used in Context proxy
    // to detect managed textures in CopySubresourceRegion / UpdateSubresource.
    [[nodiscard]]
    ManagedTexture* FindByWrapper(ID3D11Texture2D* wrapper) const {
        std::shared_lock lock(mutex_);
        auto it = wrapper_map_.find(wrapper);
        return (it != wrapper_map_.end()) ? it->second : nullptr;
    }

    // By real underlying tex_low pointer.
    [[nodiscard]]
    ManagedTexture* FindByReal(ID3D11Texture2D* real) const {
        std::shared_lock lock(mutex_);
        auto it = real_map_.find(real);
        return (it != real_map_.end()) ? it->second : nullptr;
    }

    // By fingerprint hash (for NTC .ntcpak index lookups in Phase 3).
    [[nodiscard]]
    ManagedTexture* FindByFingerprint(uint64_t fp) const {
        std::shared_lock lock(mutex_);
        auto it = fingerprint_map_.find(fp);
        return (it != fingerprint_map_.end()) ? it->second : nullptr;
    }

    // ── Iteration (for LRU eviction scan) ─────────────────────────
    //  Caller MUST hold no lock – this acquires shared_lock internally.
    //  The callback receives each ManagedTexture* and must not call
    //  Register/Unregister (would deadlock).

    template <typename Fn>
    void ForEach(Fn&& fn) const {
        std::shared_lock lock(mutex_);
        for (auto& uptr : all_textures_)
            fn(uptr.get());
    }

    [[nodiscard]]
    std::size_t Count() const {
        std::shared_lock lock(mutex_);
        return all_textures_.size();
    }

    void Clear() {
        std::vector<std::unique_ptr<ManagedTexture>> dead_active;
        std::vector<RetiredEntry> dead_retired;
        {
            std::unique_lock lock(mutex_);
            wrapper_map_.clear();
            real_map_.clear();
            fingerprint_map_.clear();
            dead_active.swap(all_textures_);
            dead_retired.swap(retired_textures_);
        }
    }

private:
    struct RetiredEntry {
        std::unique_ptr<ManagedTexture> tex;
        uint64_t                        retire_frame = 0;
    };

    mutable std::shared_mutex mutex_;

    std::unordered_map<ID3D11Texture2D*, ManagedTexture*> wrapper_map_;
    std::unordered_map<ID3D11Texture2D*, ManagedTexture*> real_map_;
    std::unordered_map<uint64_t,         ManagedTexture*> fingerprint_map_;

    // Owning storage – unique_ptr ensures cleanup
    std::vector<std::unique_ptr<ManagedTexture>> all_textures_;
    std::vector<RetiredEntry>                    retired_textures_;
};

} // namespace vstc
