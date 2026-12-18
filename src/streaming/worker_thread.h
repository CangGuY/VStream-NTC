#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Background decode + tex_full creation worker
// ═══════════════════════════════════════════════════════════════════
//
//  D3D11 Threading Rules Followed Strictly:
//    • ID3D11Device (CreateTexture2D, CreateShaderResourceView) IS
//      free-threaded → safe to invoke on this worker thread.
//    • Worker NEVER calls ImmediateContext (not thread-safe), and
//      NEVER calls DeferredContext->Map(D3D11_MAP_WRITE) on STAGING
//      resources (D3D11 spec forbids D3D11_MAP_WRITE on deferred ctx).
//
//  Pipeline:
//    1. Pop UpgradeRequest from request_ring_ (SPSC).
//    2. Acquire a PinnedSlot from PinnedPool; LZ4-decompress Mip 0
//       into the pinned RAM slot.
//    3. Create tex_full (original_desc, pInitialData=nullptr) and
//       srv_full(s) for each SRVBinding via free-threaded ID3D11Device.
//    4. Push UpgradeResult (carrying tex_full, srv_fulls, pinned_slot)
//       to result_ring_ (SPSC).
//    5. Render thread (in Present()) pops UpgradeResult (budget-gated),
//       copies Mip 0 via StagingPool → CopySubresourceRegion and
//       Mip 1..N via GPU-to-GPU CopySubresourceRegion(tex_low → tex_full),
//       atomically swaps active_srv, and returns PinnedSlot to PinnedPool.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include <d3d11.h>

#include "core/managed_texture.h"
#include "core/vstc_config.h"
#include "streaming/spsc_ring.h"

namespace vstc {

class PinnedPool;
class NtcPakArchive;
class DX12ComputeBackend;
struct RuntimeSettings;

class WorkerThread {
public:
    using RequestRing = SPSCRing<UpgradeRequest, config::kUpgradeQueueCapacity>;
    using ResultRing  = SPSCRing<UpgradeResult,  config::kUpgradeQueueCapacity>;

    bool Start(
        ID3D11Device*          real_device,
        PinnedPool*            pinned_pool,
        const NtcPakArchive*   pak_archive  = nullptr,
        DX12ComputeBackend*    dx12_backend = nullptr,
        const RuntimeSettings* settings     = nullptr,
        bool                   nodx12_mode  = false);
    void Stop();
    ~WorkerThread() { Stop(); }

    // Wake the worker after pushing to Requests().
    void NotifyWork() noexcept { wake_cv_.notify_one(); }

    RequestRing& Requests() noexcept { return request_ring_; }
    ResultRing&  Results()  noexcept { return result_ring_;  }

    [[nodiscard]] uint64_t PakHits() const noexcept { return pak_hits_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t PakGpuHits() const noexcept { return pak_gpu_hits_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t PakCpuHits() const noexcept { return pak_cpu_hits_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t PakLz4Hits() const noexcept { return pak_lz4_hits_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t Lz4Fallbacks() const noexcept { return lz4_fallbacks_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t ChannelACount() const noexcept { return channel_a_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t ChannelBCount() const noexcept { return channel_b_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] float    LastGpuCodecMs() const noexcept { return last_gpu_ms_.load(std::memory_order_relaxed); }
    [[nodiscard]] float    LastCpuCodecMs() const noexcept { return last_cpu_ms_.load(std::memory_order_relaxed); }

private:
    void ThreadFunc();
    void ProcessRequest(const UpgradeRequest& req);

    ID3D11Device*           device_      = nullptr;
    PinnedPool*             pinned_pool_ = nullptr;
    const NtcPakArchive*    pak_archive_ = nullptr;
    DX12ComputeBackend*     dx12_        = nullptr;
    const RuntimeSettings*  settings_    = nullptr;
    bool                    nodx12_mode_ = false;
    std::atomic<bool>       running_     {false};
    std::thread             thread_;
    std::mutex              wake_mutex_;
    std::condition_variable wake_cv_;

    std::vector<uint8_t>    pak_payload_scratch_;
    std::vector<uint8_t>    cpu_vnl_scratch_;
    std::vector<uint8_t>    cpu_rgba_scratch_;
    std::vector<uint8_t>    cpu_bcn_scratch_;

    std::atomic<uint64_t>   pak_hits_{0};
    std::atomic<uint64_t>   pak_gpu_hits_{0};
    std::atomic<uint64_t>   pak_cpu_hits_{0};
    std::atomic<uint64_t>   pak_lz4_hits_{0};
    std::atomic<uint64_t>   lz4_fallbacks_{0};
    std::atomic<uint64_t>   channel_a_count_{0};
    std::atomic<uint64_t>   channel_b_count_{0};
    std::atomic<float>      last_gpu_ms_{0.0f};
    std::atomic<float>      last_cpu_ms_{0.0f};

    RequestRing request_ring_;
    ResultRing  result_ring_;
};

} // namespace vstc
