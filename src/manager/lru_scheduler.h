#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Double-watermark LRU eviction scheduler
// ═══════════════════════════════════════════════════════════════════
//
//  Hysteresis with 3-frame deferred accounting:
//    Because evicted tex_full resources wait kDeferredReleaseFrames (3)
//    frames before Release() actually frees driver VRAM, DXGI's
//    CurrentUsage does not drop immediately during the eviction loop.
//
//    We compute:
//      projected_usage = max(0, info.usage_bytes - deferred.PendingBytes())
//
//    If projected_usage >= high_watermark_bytes (82%):
//      Evict LRU Hot_FullMip textures one by one, subtracting each
//      tex_full's VRAM footprint from projected_usage and recording it
//      in DeferredReleaseQueue, stopping as soon as projected_usage <=
//      low_watermark_bytes (72%).
//
// ═══════════════════════════════════════════════════════════════════
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>

#include "core/bcn_utils.h"
#include "core/managed_texture.h"
#include "core/vstc_config.h"
#include "core/vstc_log.h"
#include "manager/deferred_release.h"
#include "manager/texture_registry.h"
#include "manager/vram_monitor.h"

namespace vstc {

class LRUScheduler {
public:
    void SetWatermarks(float high, float low) noexcept {
        high_watermark_ = std::clamp(high, 0.40f, 0.95f);
        low_watermark_  = std::clamp(low, 0.30f, std::max(0.30f, high_watermark_ - 0.04f));
    }
    [[nodiscard]] float HighWatermark() const noexcept { return high_watermark_; }
    [[nodiscard]] float LowWatermark()  const noexcept { return low_watermark_; }

    uint32_t RunEviction(
        VRAMMonitor&          vram,
        TextureRegistry&      registry,
        DeferredReleaseQueue& deferred,
        uint64_t              current_frame,
        uint64_t              now_ms = ::GetTickCount64())
    {
        const VRAMInfo info = vram.Query();
        return RunEvictionWithBudget(info, registry, deferred, current_frame, now_ms);
    }

    // Separated entry point so unit/stress tests can also exercise exact
    // 82% -> 72% hysteresis deterministically against custom VRAMInfo snapshots.
    uint32_t RunEvictionWithBudget(
        const VRAMInfo&       info,
        TextureRegistry&      registry,
        DeferredReleaseQueue& deferred,
        uint64_t              current_frame,
        uint64_t              now_ms = ::GetTickCount64())
    {
        if (info.budget_bytes == 0)
            return 0;

        const uint64_t high_bytes = static_cast<uint64_t>(
            static_cast<double>(info.budget_bytes) * high_watermark_);
        const uint64_t low_bytes = static_cast<uint64_t>(
            static_cast<double>(info.budget_bytes) * low_watermark_);

        const uint64_t pending = deferred.PendingBytes();
        const uint64_t unreleased_vram = deferred.UnreleasedVramBytes();
        uint64_t projected = (info.usage_bytes > pending) ? (info.usage_bytes - pending) : 0;

        // Global cooldown + prior-batch barrier: never trigger a back-to-back eviction wave
        // while objects from the previous eviction still await COM Release(), or within 20 frames / 500ms.
        const bool wait_unreleased = (last_eviction_frame_ != 0) && (unreleased_vram > 0);
        const bool frames_cooling = (last_eviction_frame_ != 0) &&
            (current_frame >= last_eviction_frame_) &&
            ((current_frame - last_eviction_frame_) < config::kGlobalEvictCooldownFrames);
        const bool ms_cooling = (last_eviction_ms_ != 0) &&
            (now_ms >= last_eviction_ms_) &&
            ((now_ms - last_eviction_ms_) < config::kGlobalEvictCooldownMs);
        const bool global_cooldown_active = wait_unreleased || frames_cooling || ms_cooling;

        uint32_t evicted = 0;
        if (projected >= high_bytes && !global_cooldown_active) {
            candidates_.clear();
            registry.ForEach([&](ManagedTexture* tex) {
                if (tex->state.load(std::memory_order_relaxed) == TextureState::Hot_FullMip)
                    candidates_.push_back(tex);
            });

            if (!candidates_.empty()) {
                VSTC_LOG("LRU", "Projected VRAM %.1f%% (raw %.1f%%, pending %.1fMB, unreleased %.1fMB) >= %.0f%% -> evicting",
                         static_cast<double>(projected) * 100.0 / static_cast<double>(info.budget_bytes),
                         info.usage_fraction * 100.f,
                         static_cast<double>(pending) / (1024.0 * 1024.0),
                         static_cast<double>(unreleased_vram) / (1024.0 * 1024.0),
                         high_watermark_ * 100.f);

                std::sort(candidates_.begin(), candidates_.end(),
                    [](const ManagedTexture* a, const ManagedTexture* b) {
                        return a->last_used_frame.load(std::memory_order_relaxed)
                             < b->last_used_frame.load(std::memory_order_relaxed);
                    });

                for (ManagedTexture* tex : candidates_) {
                    if (projected <= low_bytes)
                        break;

                    const uint64_t full_bytes = EvictOne(tex, deferred, current_frame, now_ms);
                    if (full_bytes > 0) {
                        projected = (projected > full_bytes) ? (projected - full_bytes) : 0;
                        ++evicted;
                    }
                }

                if (evicted > 0) {
                    last_eviction_frame_ = current_frame;
                    last_eviction_ms_ = now_ms;
                    VSTC_LOG("LRU", "Evicted %u textures; projected VRAM now %.1f%% (target %.0f%%, cooldown %lluf/%llums)",
                             evicted,
                             static_cast<double>(projected) * 100.0 / static_cast<double>(info.budget_bytes),
                             low_watermark_ * 100.f,
                             static_cast<unsigned long long>(config::kGlobalEvictCooldownFrames),
                             static_cast<unsigned long long>(config::kGlobalEvictCooldownMs));
                }
            }
        }

        UpdatePressureGate(info, projected, evicted);
        return evicted;
    }

    [[nodiscard]] bool IsPressureLocked() const noexcept {
        return vram_pressure_lock_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t BelowLowStreak() const noexcept { return below_low_streak_; }
    [[nodiscard]] uint64_t LastEvictionFrame() const noexcept { return last_eviction_frame_; }
    [[nodiscard]] uint64_t LastEvictionMs() const noexcept { return last_eviction_ms_; }

    [[nodiscard]] bool CanPromoteAfterCooldown(
        const ManagedTexture* tex,
        uint64_t              current_frame,
        uint64_t              now_ms,
        double                raw_vram_fraction) const noexcept
    {
        if (vram_pressure_lock_.load(std::memory_order_acquire) || !tex)
            return false;

        const uint64_t ev_frame = tex->last_evicted_frame.load(std::memory_order_acquire);
        if (ev_frame == 0)
            return true;

        if (raw_vram_fraction > 0.0 &&
            raw_vram_fraction < static_cast<double>(config::kEvictionCooldownBypassFraction))
        {
            return true;
        }

        const bool frames_ok =
            (current_frame >= ev_frame) &&
            ((current_frame - ev_frame) >= config::kEvictionCooldownFrames);
        const uint64_t ev_ms = tex->last_evicted_ms.load(std::memory_order_acquire);
        const bool ms_ok =
            (ev_ms == 0) ||
            (now_ms >= ev_ms && (now_ms - ev_ms) >= config::kEvictionCooldownMs);
        return frames_ok && ms_ok;
    }

private:
    void UpdatePressureGate(const VRAMInfo& info, uint64_t projected, uint32_t evicted_now) noexcept {
        if (info.budget_bytes == 0) return;

        const uint64_t high_bytes = static_cast<uint64_t>(
            static_cast<double>(info.budget_bytes) * high_watermark_);
        const uint64_t low_bytes = static_cast<uint64_t>(
            static_cast<double>(info.budget_bytes) * low_watermark_);

        if (evicted_now > 0 || projected >= high_bytes || info.usage_bytes >= high_bytes) {
            if (!vram_pressure_lock_.load(std::memory_order_relaxed)) {
                VSTC_LOG("LRU", "VRAM pressure lock ENGAGED (projected=%.1f%%, raw=%.1f%%) -> halting upgrades until physical VRAM < %.0f%% for %u frames",
                         static_cast<double>(projected) * 100.0 / static_cast<double>(info.budget_bytes),
                         info.usage_fraction * 100.f,
                         low_watermark_ * 100.f,
                         config::kVRAMPressureUnlockFrames);
            }
            vram_pressure_lock_.store(true, std::memory_order_release);
            below_low_streak_ = 0;
            return;
        }

        if (vram_pressure_lock_.load(std::memory_order_relaxed)) {
            // Release ONLY once real physical OS usage & projected usage remain < low_watermark_ continuously.
            if (info.usage_bytes < low_bytes && projected < low_bytes) {
                ++below_low_streak_;
                if (below_low_streak_ >= config::kVRAMPressureUnlockFrames) {
                    vram_pressure_lock_.store(false, std::memory_order_release);
                    below_low_streak_ = 0;
                    VSTC_LOG("LRU", "VRAM pressure lock RELEASED (physical VRAM %.1f%% < %.0f%% for %u consecutive frames)",
                             info.usage_fraction * 100.f,
                             low_watermark_ * 100.f,
                             config::kVRAMPressureUnlockFrames);
                }
            } else {
                below_low_streak_ = 0;
            }
        }
    }

    uint64_t EvictOne(ManagedTexture* tex, DeferredReleaseQueue& deferred, uint64_t frame, uint64_t now_ms) {
        const auto& orig = tex->original_desc;
        const uint64_t full_bytes = bcn::TotalMipChainSize64(
            orig.Format, orig.Width, orig.Height, orig.MipLevels) *
            std::max<uint64_t>(1ull, orig.ArraySize);

        {
            std::lock_guard lock(tex->srv_mutex);
            for (auto& binding : tex->srv_bindings) {
                binding->active_srv.store(binding->srv_low, std::memory_order_release);
                auto* sf = binding->srv_full.exchange(nullptr, std::memory_order_acq_rel);
                if (sf) deferred.Enqueue(sf, frame, 0);
            }
        }

        auto* tf = tex->tex_full.exchange(nullptr, std::memory_order_acq_rel);
        if (tf) deferred.Enqueue(tf, frame, full_bytes);

        tex->last_evicted_frame.store(frame, std::memory_order_release);
        tex->last_evicted_ms.store(now_ms, std::memory_order_release);
        tex->state.store(TextureState::Cold_LowMip, std::memory_order_release);
        tex->upgrade_queued.store(false, std::memory_order_release);
        tex->want_upgrade.store(false, std::memory_order_release);

        VSTC_LOG("LRU", "Evicted tex id=%u (fp=%016llx, %.2fMB) to Cold_LowMip",
                 tex->id, tex->fingerprint,
                 static_cast<double>(full_bytes) / (1024.0 * 1024.0));
        return tf ? full_bytes : 0;
    }

    float                        high_watermark_      = config::kVRAMHighWatermark;
    float                        low_watermark_       = config::kVRAMLowWatermark;
    std::atomic<bool>            vram_pressure_lock_{false};
    uint32_t                     below_low_streak_    = 0;
    uint64_t                     last_eviction_frame_ = 0;
    uint64_t                     last_eviction_ms_    = 0;
    std::vector<ManagedTexture*> candidates_;
};

} // namespace vstc
