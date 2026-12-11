#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  3-frame deferred COM object release queue
// ═══════════════════════════════════════════════════════════════════
//
//  When a texture is evicted from Hot_FullMip → Cold_LowMip, its
//  tex_full and srv_full MUST NOT be Release()'d on the same frame:
//  the GPU command queue may still reference them.
//
//  Also tracks total queued VRAM bytes (`pending_bytes_`) so that
//  LRUScheduler knows how much VRAM is already scheduled to be freed
//  within the next 3 frames and avoids single-frame over-eviction.
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <mutex>
#include <vector>

#include <Unknwn.h>

#include "core/vstc_config.h"

namespace vstc {

class DeferredReleaseQueue {
public:
    void Enqueue(IUnknown* obj, uint64_t current_frame, uint64_t vram_bytes = 0) {
        if (!obj) return;
        std::lock_guard lock(mutex_);
        pending_.push_back({obj, current_frame, vram_bytes});
        unreleased_vram_bytes_ += vram_bytes;
        pending_bytes_ += vram_bytes;
    }

    void Tick(uint64_t current_frame, uint64_t completed_gpu_frame = UINT64_MAX) {
        std::vector<IUnknown*> to_release;
        {
            std::lock_guard lock(mutex_);
            for (std::size_t i = pending_.size(); i-- > 0; ) {
                auto& e = pending_[i];
                const bool frames_ok =
                    (current_frame >= e.retire_frame) &&
                    (current_frame - e.retire_frame >= config::kDeferredReleaseFrames);
                const bool gpu_ok = (completed_gpu_frame >= e.retire_frame);
                if (frames_ok && gpu_ok) {
                    if (unreleased_vram_bytes_ >= e.vram_bytes)
                        unreleased_vram_bytes_ -= e.vram_bytes;
                    else
                        unreleased_vram_bytes_ = 0;

                    // Keep pending_bytes_ accounted across the post-Release DXGI grace window
                    // so QueryVideoMemoryInfo lag does not trigger a second eviction cascade.
                    if (e.vram_bytes > 0) {
                        released_grace_.push_back({current_frame, e.vram_bytes});
                    }

                    to_release.push_back(e.object);
                    e = pending_.back();
                    pending_.pop_back();
                }
            }

            for (std::size_t i = released_grace_.size(); i-- > 0; ) {
                auto& g = released_grace_[i];
                const bool grace_ok =
                    (current_frame >= g.release_frame) &&
                    (current_frame - g.release_frame >= config::kDxgiPostReleaseGraceFrames);
                if (grace_ok) {
                    if (pending_bytes_ >= g.vram_bytes)
                        pending_bytes_ -= g.vram_bytes;
                    else
                        pending_bytes_ = 0;

                    g = released_grace_.back();
                    released_grace_.pop_back();
                }
            }
        }
        for (IUnknown* obj : to_release) {
            if (obj) obj->Release();
        }
    }

    void Flush() {
        std::vector<Entry> to_release;
        {
            std::lock_guard lock(mutex_);
            to_release.swap(pending_);
            released_grace_.clear();
            unreleased_vram_bytes_ = 0;
            pending_bytes_ = 0;
        }
        for (auto& e : to_release) {
            if (e.object) e.object->Release();
        }
    }

    [[nodiscard]] std::size_t PendingCount() const noexcept {
        std::lock_guard lock(mutex_);
        return pending_.size();
    }
    [[nodiscard]] uint64_t PendingBytes() const noexcept {
        std::lock_guard lock(mutex_);
        return pending_bytes_;
    }
    [[nodiscard]] uint64_t UnreleasedVramBytes() const noexcept {
        std::lock_guard lock(mutex_);
        return unreleased_vram_bytes_;
    }

private:
    struct Entry {
        IUnknown* object       = nullptr;
        uint64_t  retire_frame = 0;
        uint64_t  vram_bytes   = 0;
    };
    struct GraceEntry {
        uint64_t release_frame = 0;
        uint64_t vram_bytes    = 0;
    };
    mutable std::mutex      mutex_;
    std::vector<Entry>      pending_;
    std::vector<GraceEntry> released_grace_;
    uint64_t                unreleased_vram_bytes_ = 0;
    uint64_t                pending_bytes_         = 0;
};

} // namespace vstc
