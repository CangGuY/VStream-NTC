#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Global coordinator (singleton per game process)
// ═══════════════════════════════════════════════════════════════════
//
//  Owns all subsystems:
//    • TextureRegistry   – master list of managed textures
//    • SRVMap            – lock-free hot-path SRV lookup
//    • DeferredReleaseQueue – 3-frame delayed COM release
//    • LRUScheduler      – double-watermark eviction
//    • VRAMMonitor       – IDXGIAdapter3 VRAM query
//    • StagingPool       – pre-allocated upload buffers
//    • WorkerThread      – background LZ4 decode + upload
//
//  Also stores the proxy pointers so they can be returned from
//  GetImmediateContext / GetDevice.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include <d3d11_4.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "core/managed_texture.h"
#include "core/vstc_config.h"
#include "core/vstc_settings.h"
#include "dump/texture_dumper.h"
#include "gpu/dx12_compute_backend.h"
#include "manager/srv_map.h"
#include "manager/texture_registry.h"
#include "manager/deferred_release.h"
#include "manager/lru_scheduler.h"
#include "manager/vram_monitor.h"
#include "pak/ntcpak_archive.h"
#include "streaming/pinned_pool.h"
#include "streaming/staging_pool.h"
#include "streaming/staging_shadow.h"
#include "streaming/worker_thread.h"

namespace vstc {

class DeviceProxy;
class ContextProxy;
class SwapChainProxy;

class VSTCCore {
public:
    VSTCCore() = default;
    ~VSTCCore() { Shutdown(); }

    // Non-copyable
    VSTCCore(const VSTCCore&)            = delete;
    VSTCCore& operator=(const VSTCCore&) = delete;

    // ── Initialisation (called from D3D11CreateDevice[AndSwapChain]) ─
    bool Init(ID3D11Device* real_device, ID3D11DeviceContext* real_context);
    void Shutdown();
    [[nodiscard]] bool IsInitialised() const noexcept { return initialised_; }

    // ── Per-frame tick (called from SwapChainProxy::Present or VR fallback) ─
    void OnPrePresent(bool from_real_present = true);
    // Called from immediate-context Flush / ExecuteCommandList / OMSetRenderTargets
    // when OpenXR VR stops calling desktop IDXGISwapChain::Present.
    void MaybeTickVrFrame() noexcept;

    // ── Subsystem accessors ───────────────────────────────────────
    TextureRegistry&      Registry()      noexcept { return registry_; }
    SRVMap&               SrvMap()        noexcept { return srv_map_; }
    DeferredReleaseQueue& Deferred()      noexcept { return deferred_; }
    LRUScheduler&         LRU()           noexcept { return lru_; }
    VRAMMonitor&          VRAM()          noexcept { return vram_; }
    PinnedPool&           Pinned()        noexcept { return pinned_; }
    StagingPool&          Staging()       noexcept { return staging_; }
    StagingShadowTracker& Shadow()        noexcept { return shadow_; }
    WorkerThread&         Worker()        noexcept { return worker_; }
    const NtcPakArchive&  PakArchive()    const noexcept { return pak_archive_; }
    DX12ComputeBackend&   DX12Backend()   noexcept { return dx12_backend_; }
    const DX12ComputeBackend& DX12Backend() const noexcept { return dx12_backend_; }
    TextureDumper&        Dumper()        noexcept { return dumper_; }
    const RuntimeSettings& Settings()     const noexcept { return settings_; }

    [[nodiscard]] BackendMode ActiveBackend() const noexcept { return active_backend_; }
    [[nodiscard]] bool UseNoDx12() const noexcept { return active_backend_ == BackendMode::NoDx12; }
    [[nodiscard]] bool HasNeuralDecoder() const noexcept {
        return UseNoDx12() || dx12_backend_.IsReady();
    }
    [[nodiscard]] bool HasColdComputeReady() const noexcept {
        return UseNoDx12() || dx12_backend_.IsReady();
    }
    [[nodiscard]] const char* BackendName() const noexcept;
    bool DownsampleColdMip(
        DXGI_FORMAT           fmt,
        uint32_t              src_w,
        uint32_t              src_h,
        uint32_t              low_w,
        uint32_t              low_h,
        uint32_t              div_shift,
        const uint8_t*        src_bcn,
        uint32_t              src_bytes,
        std::vector<uint8_t>& out_low_bcn,
        float*                out_ms = nullptr);

    // ── ManagedTexture lifetime & upgrade dispatch ────────────────
    void     AddManagedRef(ManagedTexture* tex) noexcept;
    void     ReleaseManagedRef(ManagedTexture* tex);
    [[nodiscard]] bool CanEnqueueTexture(const ManagedTexture* tex, uint64_t frame) const noexcept;
    void     TryEnqueueUpgrade(ManagedTexture* tex, uint64_t frame) noexcept;
    bool     TryCompressAndTrackMip0(
        ManagedTexture* tex,
        const uint8_t*  mip0_data,
        uint32_t        mip0_bytes,
        uint32_t        row_pitch,
        bool            enforce_ram_budget) noexcept;
    void     DiscardTrackedMip0(ManagedTexture* tex) noexcept;
    void     RecordDownsampleStats(float gpu_ms) noexcept;
    bool     IsUpgradePaused() const noexcept {
        return upgrade_paused_.load(std::memory_order_acquire) || lru_.IsPressureLocked();
    }
    void     MarkDeferredUpgradeHint() noexcept {
        has_deferred_hints_.store(true, std::memory_order_release);
    }
    void     RecordDeferredContext() noexcept {
        stats_.deferred_contexts.fetch_add(1, std::memory_order_relaxed);
    }
    void     RecordDeferredSrvHit() noexcept {
        stats_.deferred_srv_hits.fetch_add(1, std::memory_order_relaxed);
    }
    void     EnterDeferredBind() noexcept {
        ::AcquireSRWLockShared(&deferred_srw_);
        active_deferred_binders_.fetch_add(1, std::memory_order_acq_rel);
    }
    void     ExitDeferredBind() noexcept {
        active_deferred_binders_.fetch_sub(1, std::memory_order_release);
        ::ReleaseSRWLockShared(&deferred_srw_);
    }
    [[nodiscard]] bool TryEnterExclusiveDeferred() noexcept {
        return ::TryAcquireSRWLockExclusive(&deferred_srw_) != 0;
    }
    void     ExitExclusiveDeferred() noexcept {
        ::ReleaseSRWLockExclusive(&deferred_srw_);
    }
    uint32_t NextTextureId() noexcept {
        return next_tex_id_.fetch_add(1, std::memory_order_relaxed);
    }

    // ── Frame counter ─────────────────────────────────────────────
    uint64_t CurrentFrame() const noexcept {
        return frame_counter_.load(std::memory_order_relaxed);
    }

    // ── Proxy lifecycle tracking ──────────────────────────────────
    void OnProxyCreated() noexcept { top_proxy_refs_.fetch_add(1, std::memory_order_relaxed); }
    void OnProxyDestroyed() {
        if (top_proxy_refs_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            Shutdown();
    }
    void SetDeviceProxy(DeviceProxy* p)      noexcept { device_proxy_  = p; }
    void SetContextProxy(ContextProxy* p)    noexcept { context_proxy_ = p; }
    void SetSwapChainProxy(SwapChainProxy* p) noexcept { swapchain_proxy_ = p; }

    DeviceProxy*    GetDeviceProxy()    const noexcept { return device_proxy_; }
    ContextProxy*   GetContextProxy()   const noexcept { return context_proxy_; }
    SwapChainProxy* GetSwapChainProxy() const noexcept { return swapchain_proxy_; }

    // ── Real device (for worker thread texture creation) ──────────
    ID3D11Device*        RealDevice()  const noexcept { return real_device_; }
    ID3D11DeviceContext* RealContext() const noexcept { return real_context_; }

    // ── Texture management gate ───────────────────────────────────
    //  Returns true if a texture desc qualifies for managed mip stripping.
    static bool ShouldManage(const D3D11_TEXTURE2D_DESC& desc) noexcept;
    bool CanManageMip1(const D3D11_TEXTURE2D_DESC& desc, bool has_initial_data) const noexcept;
    bool CanManageStaticArrayOrRgba8(const D3D11_TEXTURE2D_DESC& desc, bool has_initial_data) const noexcept;
    bool CheckAndRecordManage(
        const D3D11_TEXTURE2D_DESC& desc,
        bool                        has_initial_data = false,
        bool*                       out_is_mip1      = nullptr) noexcept;

    struct FilterStats {
        std::atomic<uint64_t> total_tex2d{0};
        std::atomic<uint64_t> managed{0};
        std::atomic<uint64_t> managed_mip1{0};
        std::atomic<uint64_t> managed_initial_data{0};
        std::atomic<uint64_t> managed_deferred_stream{0};
        std::atomic<uint64_t> skip_size{0};
        std::atomic<uint64_t> skip_bcn{0};
        std::atomic<uint64_t> skip_mips{0};
        std::atomic<uint64_t> skip_bind_usage{0};
        std::atomic<uint64_t> skip_other{0};
        std::atomic<uint64_t> deferred_contexts{0};
        std::atomic<uint64_t> deferred_srv_hits{0};
    };
    FilterStats& Stats() noexcept { return stats_; }

    // ── Live stall watchdog counters (zero-cost atomics) ──────────
    struct ActivityCounters {
        std::atomic<uint32_t> in_create_tex{0};
        std::atomic<uint32_t> in_real_create_tex{0};
        std::atomic<uint32_t> in_mip1_ds{0};
        std::atomic<uint32_t> in_create_srv{0};
        std::atomic<uint32_t> in_present{0};
    };
    ActivityCounters& Activity() noexcept { return activity_; }

    // ── Proxy back-pointers ───────────────────────────────────────

private:
    // ── Per-frame logic (called from OnPrePresent) ────────────────
    void PollUploadTimestamp();
    void DrainCompletedUpgrades(uint64_t frame, bool tdr_paused);
    bool UploadSingleUpgrade(UpgradeResult& res, uint64_t frame, uint32_t& bytes_uploaded);
    bool AdvanceSliceUpload(uint64_t frame, uint32_t& bytes_uploaded);
    bool CaptureTextureForDump(ManagedTexture* tex);
    void PollDumperHotkeysAndCapture(uint64_t frame);
    void LogTelemetryIfDue(uint64_t frame);
    void StartWatchdog();
    void StopWatchdog();
    void WatchdogLoop();

    struct ActiveSliceUpload {
        UpgradeResult res{};
        uint32_t      next_block_y  = 0;
        uint32_t      total_block_y = 0;
        uint32_t      compact_pitch = 0;
        bool          active        = false;
    };

    // ── Subsystems ────────────────────────────────────────────────
    RuntimeSettings       settings_;
    NtcPakArchive         pak_archive_;
    DX12ComputeBackend    dx12_backend_;
    TextureDumper         dumper_;

    TextureRegistry       registry_;
    SRVMap                srv_map_;
    DeferredReleaseQueue  deferred_;
    LRUScheduler          lru_;
    VRAMMonitor           vram_;
    PinnedPool            pinned_;
    StagingPool           staging_;
    StagingShadowTracker  shadow_;
    WorkerThread          worker_;

    // ── Per-frame TDR upload budget & GPU event fence ring ────────
    void PollFrameFences();
    void IssueFrameFence(uint64_t frame);

    static constexpr uint32_t kFrameFenceCount = 8;
    struct FrameFenceSlot {
        ID3D11Query* query   = nullptr;
        uint64_t     frame   = 0;
        bool         pending = false;
    };
    FrameFenceSlot            frame_fences_[kFrameFenceCount]{};
    uint64_t                  completed_gpu_frame_ = 0;

    ID3D11Query*              gpu_ts_disjoint_ = nullptr;
    ID3D11Query*              gpu_ts_begin_    = nullptr;
    ID3D11Query*              gpu_ts_end_      = nullptr;
    bool                      gpu_ts_pending_  = false;
    float                     last_upload_ms_  = 0.0f;
    uint32_t                  paused_frames_   = 0;
    bool                      prev_f9_down_    = false;
    std::deque<UpgradeResult> pending_results_;
    ActiveSliceUpload         active_slice_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> real_context4_;

    // ── State & telemetry ─────────────────────────────────────────
    std::atomic<uint64_t> frame_counter_{0};
    std::atomic<uint32_t> next_tex_id_{1};
    std::atomic<uint32_t> in_flight_upgrades_{0};
    std::atomic<uint32_t> top_proxy_refs_{0};
    std::atomic<uint32_t> active_deferred_binders_{0};
    SRWLOCK               deferred_srw_ = SRWLOCK_INIT;
    std::atomic<bool>     upgrade_paused_{false};
    std::atomic<bool>     has_deferred_hints_{false};
    std::atomic<double>   last_vram_fraction_{0.0};
    std::atomic<uint64_t> total_lz4_ram_bytes_{0};
    std::atomic<float>    last_downsample_ms_{0.0f};
    std::atomic<uint64_t> downsample_count_{0};
    BackendMode           active_backend_      = BackendMode::Dx12;
    bool                  lru_cooldown_active_ = false;
    FilterStats           stats_;
    uint64_t              last_log_qpc_          = 0;
    uint64_t              last_log_frame_        = 0;
    uint64_t              accum_pre_present_qpc_ = 0;
    uint64_t              qpc_freq_              = 1;
    uint64_t              total_upgrades_        = 0;
    uint64_t              total_evictions_       = 0;
    bool                  initialised_           = false;
    ActivityCounters      activity_;
    std::atomic<uint64_t> last_present_qpc_{0};
    std::atomic<uint64_t> last_real_present_qpc_{0};
    std::atomic_flag      vr_tick_busy_ = ATOMIC_FLAG_INIT;
    std::atomic<DWORD>    render_tid_{0};
    std::mutex            watchdog_mutex_;
    std::condition_variable watchdog_cv_;
    bool                  watchdog_stop_         = false;
    std::thread           watchdog_thread_;

    // ── Back-pointers ─────────────────────────────────────────────
    ID3D11Device*         real_device_      = nullptr;
    ID3D11DeviceContext*  real_context_     = nullptr;
    DeviceProxy*          device_proxy_     = nullptr;
    ContextProxy*         context_proxy_    = nullptr;
    SwapChainProxy*       swapchain_proxy_  = nullptr;
};

// ── RAII shared guard for Deferred Context & command-list paths ───
struct DeferredBindGuard {
    VSTCCore* core = nullptr;
    DeferredBindGuard(VSTCCore* c, bool acquire = true) noexcept {
        if (c && acquire) {
            core = c;
            core->EnterDeferredBind();
        }
    }
    ~DeferredBindGuard() noexcept {
        if (core) core->ExitDeferredBind();
    }
    DeferredBindGuard(const DeferredBindGuard&) = delete;
    DeferredBindGuard& operator=(const DeferredBindGuard&) = delete;
};

// ── Global instance ───────────────────────────────────────────────
//  Exactly one per game process.  Initialised in D3D11CreateDevice.
inline VSTCCore* g_core = nullptr;

} // namespace vstc
