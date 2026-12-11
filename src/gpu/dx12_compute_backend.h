#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  DX12 Compute Worker Device (<= 64 MB Pool) &
//                  Channel A (SHARED_NTHANDLE) / Channel B Write-Back
// ═══════════════════════════════════════════════════════════════════
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "codec/cold_codec_backend.h"
#include "codec/libntc_adapter.h"
#include "core/vstc_settings.h"

namespace vstc {

enum class FormatBucket : uint8_t {
    BC1_UNORM = 0,
    BC1_SRGB,
    BC2_UNORM,
    BC2_SRGB,
    BC3_UNORM,
    BC3_SRGB,
    BC4_UNORM,
    BC4_SNORM,
    BC5_UNORM,
    BC5_SNORM,
    BC7_UNORM,
    BC7_SRGB,
    Count
};

/// Standalone DX12 Compute worker bound to the same GPU adapter LUID as the game's
/// DX11 device. Owns a fixed <= 64 MB reusable scratch/decode/encode pool, compiles
/// HLSL decode & BCn encode pipelines at startup, probes Channel A per-format support,
/// and supports optional official `libntc.dll` dispatch on the same DX12 device.
class DX12ComputeBackend final : public IColdCodecBackend {
public:
    bool Init(
        ID3D11Device*        d3d11_device,
        WriteBackChannelMode channel_mode,
        const std::wstring&  libntc_path);

    void Shutdown();
    ~DX12ComputeBackend() override { Shutdown(); }

    [[nodiscard]] bool IsReady() const noexcept {
        return ready_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool SupportsChannelA(DXGI_FORMAT fmt) const noexcept;
    [[nodiscard]] ID3D11Fence* SharedDX11Fence() const noexcept { return dx11_fence_.Get(); }
    [[nodiscard]] ID3D12Device* D3D12Device() const noexcept { return d3d12_dev_.Get(); }
    [[nodiscard]] uint32_t PoolAllocatedBytes() const noexcept { return pool_total_bytes_; }
    [[nodiscard]] bool IsLegacyPoolMode() const noexcept { return legacy_pool_mode_; }
    [[nodiscard]] uint64_t IdleFrames(uint64_t current_frame) noexcept;
    bool ReleasePoolIfIdle();

    [[nodiscard]] vstc::ColdCodecId CodecId() const noexcept override {
        return vstc::ColdCodecId::VstcNeuralLatent;
    }
    [[nodiscard]] const char* Name() const noexcept override {
        return "DX12Compute(VstcNeural+BCn)";
    }

    bool EncodeOffline(
        DXGI_FORMAT           fmt,
        uint32_t              width,
        uint32_t              height,
        const uint8_t*        mip0_bcn,
        uint32_t              mip0_bytes,
        std::vector<uint8_t>& out_payload) override;

    ColdDecodeResult DecodeToBCn(
        const ColdDecodeRequest& req,
        uint8_t*                 host_dst,
        uint32_t                 host_dst_capacity) override;

    /// Thread-safe GPU decode + 2x2 (div_shift=1) or 4x4 (div_shift=2) box filter +
    /// fast GPU BCn re-encode inside the fixed <=56 MB DX12 compute pool.
    bool DownsampleBCnMip(
        DXGI_FORMAT           fmt,
        uint32_t              src_w,
        uint32_t              src_h,
        uint32_t              low_w,
        uint32_t              low_h,
        uint32_t              div_shift,
        const uint8_t*        src_bcn,
        uint32_t              src_bytes,
        std::vector<uint8_t>& out_low_bcn,
        float*                out_gpu_ms = nullptr);

private:
    bool CreateRootSignaturesAndPSOs();
    bool CreateFixedPool();
    void ProbeChannelASupport(ID3D11Device* d3d11_device, WriteBackChannelMode mode);
    void WaitForFenceCPU(uint64_t val);
    void TouchActivity() noexcept { activity_seq_.fetch_add(1, std::memory_order_release); }

    static int ToFormatBucket(DXGI_FORMAT fmt) noexcept;

    std::atomic<bool> ready_{false};
    std::mutex        exec_mutex_;
    bool              legacy_pool_mode_ = false;
    std::atomic<uint64_t> activity_seq_{0};
    std::atomic<uint64_t> observed_seq_{0};
    std::atomic<uint64_t> last_active_frame_{0};

    Microsoft::WRL::ComPtr<ID3D12Device>              d3d12_dev_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue>        queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator>    cmd_alloc_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd_list_;
    Microsoft::WRL::ComPtr<ID3D12Fence>               fence_;
    HANDLE                                            fence_event_        = nullptr;
    HANDLE                                            shared_fence_handle_ = nullptr;
    uint64_t                                          fence_value_        = 0;

    Microsoft::WRL::ComPtr<ID3D11Fence>               dx11_fence_;

    // Slim <= 24 MB lazy pool (5.5 MB upload, 10.5 MB latent, 4 MB rgba, 2 MB bcn, 2 MB readback)
    // or legacy 56 MB pool when VSTC_DX12_LEGACY_POOL=1.
    Microsoft::WRL::ComPtr<ID3D12Resource>            upload_buf_;
    Microsoft::WRL::ComPtr<ID3D12Resource>            latent_buf_;
    Microsoft::WRL::ComPtr<ID3D12Resource>            decoded_rgba_buf_;
    Microsoft::WRL::ComPtr<ID3D12Resource>            bcn_out_buf_;
    Microsoft::WRL::ComPtr<ID3D12Resource>            readback_buf_;
    uint32_t                                          upload_pool_bytes_ = 0;
    uint32_t                                          latent_pool_bytes_ = 0;
    uint32_t                                          rgba_pool_bytes_   = 0;
    uint32_t                                          bcn_out_bytes_     = 0;
    uint32_t                                          readback_bytes_    = 0;
    uint32_t                                          pool_total_bytes_  = 0;

    Microsoft::WRL::ComPtr<ID3D12QueryHeap>           ts_query_heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource>            ts_readback_buf_;
    uint64_t                                          ts_freq_          = 1;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>      desc_heap_;
    uint32_t                                          desc_inc_size_    = 0;

    Microsoft::WRL::ComPtr<ID3D12RootSignature>       decompress_rs_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>       decompress_pso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>       encode_rs_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>       encode_pso_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>       downsample_rs_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>       downsample_pso_;

    std::vector<uint8_t>                              cpu_unpack_scratch_;
    std::array<bool, static_cast<size_t>(FormatBucket::Count)> channel_a_ok_{};
    LibNtcAdapter                                     libntc_;
};

} // namespace vstc
