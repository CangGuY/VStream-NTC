// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  DX12 Compute Worker Device Implementation
// ═══════════════════════════════════════════════════════════════════
#include "gpu/dx12_compute_backend.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <lz4.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "codec/bcn_cpu_codec.h"
#include "codec/neural_latent_codec.h"
#include "core/bcn_utils.h"
#include "core/vstc_log.h"
#include "gpu/dx12_compute_shaders.h"

namespace vstc {

namespace {

using Microsoft::WRL::ComPtr;

// Slim <= 24 MB lazy DX12 Compute Pool (default)
constexpr uint32_t kSlimUploadPoolBytes  = 5u * 1024u * 1024u + 512u * 1024u;  // 5.5 MB
constexpr uint32_t kSlimLatentPoolBytes  = 10u * 1024u * 1024u + 512u * 1024u; // 10.5 MB (fits 4096x4096 VNL1)
constexpr uint32_t kSlimDecodedRgbaBytes = 4u * 1024u * 1024u;                 // 4.0 MB
constexpr uint32_t kSlimBcnOutBytes      = 2u * 1024u * 1024u;                 // 2.0 MB
constexpr uint32_t kSlimReadbackBytes    = 2u * 1024u * 1024u;                 // 2.0 MB
constexpr uint32_t kSlimTotalPool        =
    kSlimUploadPoolBytes + kSlimLatentPoolBytes + kSlimDecodedRgbaBytes + kSlimBcnOutBytes + kSlimReadbackBytes;
static_assert(kSlimTotalPool == 24u * 1024u * 1024u);
static_assert(kSlimTotalPool <= config::kGpuComputePoolBytes);

// Legacy 56 MB fixed DX12 Pool (enabled only via VSTC_DX12_LEGACY_POOL=1 for benchmarks)
constexpr uint32_t kLegacyUploadPoolBytes  = 16u * 1024u * 1024u;
constexpr uint32_t kLegacyLatentPoolBytes  = 16u * 1024u * 1024u;
constexpr uint32_t kLegacyDecodedRgbaBytes = 16u * 1024u * 1024u;
constexpr uint32_t kLegacyBcnOutBytes      = 4u  * 1024u * 1024u;
constexpr uint32_t kLegacyReadbackBytes    = 4u  * 1024u * 1024u;
constexpr uint32_t kLegacyTotalPool        =
    kLegacyUploadPoolBytes + kLegacyLatentPoolBytes + kLegacyDecodedRgbaBytes + kLegacyBcnOutBytes + kLegacyReadbackBytes;
static_assert(kLegacyTotalPool == 56u * 1024u * 1024u);

bool ShouldUseLegacyDx12Pool() noexcept {
    wchar_t buf[16]{};
    const DWORD len = ::GetEnvironmentVariableW(L"VSTC_DX12_LEGACY_POOL", buf, 16);
    if (len == 0 || len >= 16) return false;
    return (buf[0] == L'1' || buf[0] == L'y' || buf[0] == L'Y' || buf[0] == L't' || buf[0] == L'T');
}

uint32_t AlignUp(uint32_t val, uint32_t align) noexcept {
    return (val + (align - 1u)) & ~(align - 1u);
}

ComPtr<ID3D12Resource> CreatePooledBuffer(
    ID3D12Device*         dev,
    D3D12_HEAP_TYPE       heap_type,
    uint32_t              bytes,
    D3D12_RESOURCE_FLAGS  flags,
    D3D12_RESOURCE_STATES initial_state)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap_type;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width            = bytes;
    rd.Height           = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels        = 1;
    rd.Format           = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags            = flags;

    ComPtr<ID3D12Resource> res;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                            initial_state, nullptr, IID_PPV_ARGS(&res))))
    {
        return nullptr;
    }
    return res;
}

bool CompileCS(const char* src, ComPtr<ID3DBlob>& out_blob) {
    ComPtr<ID3DBlob> err;
    const HRESULT hr = ::D3DCompile(
        src, std::strlen(src), nullptr, nullptr, nullptr,
        "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        &out_blob, &err);
    if (err && err->GetBufferSize() > 0) {
        VSTC_WARN("DX12", "HLSL compiler msg: %.*s",
                  static_cast<int>(err->GetBufferSize()),
                  static_cast<const char*>(err->GetBufferPointer()));
    }
    if (FAILED(hr) || !out_blob) {
        return false;
    }
    return true;
}

D3D12_RESOURCE_BARRIER TransitionBarrier(
    ID3D12Resource*       res,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = res;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter  = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

D3D12_RESOURCE_BARRIER UavBarrier(ID3D12Resource* res) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    return b;
}

constexpr DXGI_FORMAT kBucketFormats[static_cast<size_t>(FormatBucket::Count)] = {
    DXGI_FORMAT_BC1_UNORM,
    DXGI_FORMAT_BC1_UNORM_SRGB,
    DXGI_FORMAT_BC2_UNORM,
    DXGI_FORMAT_BC2_UNORM_SRGB,
    DXGI_FORMAT_BC3_UNORM,
    DXGI_FORMAT_BC3_UNORM_SRGB,
    DXGI_FORMAT_BC4_UNORM,
    DXGI_FORMAT_BC4_SNORM,
    DXGI_FORMAT_BC5_UNORM,
    DXGI_FORMAT_BC5_SNORM,
    DXGI_FORMAT_BC7_UNORM,
    DXGI_FORMAT_BC7_UNORM_SRGB,
};

uint32_t FormatKindForDXGI(DXGI_FORMAT fmt, uint32_t& is_snorm) noexcept {
    is_snorm = (fmt == DXGI_FORMAT_BC4_SNORM || fmt == DXGI_FORMAT_BC5_SNORM) ? 1u : 0u;
    switch (bcn::ToTypeless(fmt)) {
        case DXGI_FORMAT_BC1_TYPELESS: return 1u;
        case DXGI_FORMAT_BC2_TYPELESS: return 2u;
        case DXGI_FORMAT_BC3_TYPELESS: return 3u;
        case DXGI_FORMAT_BC4_TYPELESS: return 4u;
        case DXGI_FORMAT_BC5_TYPELESS: return 5u;
        default:                       return 7u;
    }
}

double QueryMillisSince(LARGE_INTEGER t0) noexcept {
    LARGE_INTEGER t1{}, freq{};
    ::QueryPerformanceCounter(&t1);
    ::QueryPerformanceFrequency(&freq);
    if (freq.QuadPart <= 0 || t1.QuadPart <= t0.QuadPart) return 0.0;
    return static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

} // namespace

int DX12ComputeBackend::ToFormatBucket(DXGI_FORMAT fmt) noexcept {
    for (int i = 0; i < static_cast<int>(FormatBucket::Count); ++i) {
        if (kBucketFormats[i] == fmt) return i;
    }
    return -1;
}

bool DX12ComputeBackend::Init(
    ID3D11Device*        d3d11_device,
    WriteBackChannelMode channel_mode,
    const std::wstring&  libntc_path)
{
    Shutdown();
    if (!d3d11_device) return false;

    ComPtr<IDXGIDevice> dxgi_dev;
    if (FAILED(d3d11_device->QueryInterface(IID_PPV_ARGS(&dxgi_dev))))
        return false;

    ComPtr<IDXGIAdapter> dx11_adapter;
    if (FAILED(dxgi_dev->GetAdapter(&dx11_adapter)))
        return false;

    DXGI_ADAPTER_DESC adesc{};
    if (FAILED(dx11_adapter->GetDesc(&adesc)))
        return false;

    ComPtr<IDXGIFactory4> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return false;

    ComPtr<IDXGIAdapter1> dx12_adapter;
    if (FAILED(factory->EnumAdapterByLuid(adesc.AdapterLuid, IID_PPV_ARGS(&dx12_adapter)))) {
        VSTC_WARN("DX12", "EnumAdapterByLuid failed; DX12 compute worker disabled");
        return false;
    }

    if (FAILED(::D3D12CreateDevice(dx12_adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d3d12_dev_)))) {
        VSTC_WARN("DX12", "D3D12CreateDevice failed; falling back to CPU/Channel B");
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (FAILED(d3d12_dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) {
        Shutdown();
        return false;
    }
    queue_->GetTimestampFrequency(&ts_freq_);
    if (ts_freq_ == 0) ts_freq_ = 1;

    if (FAILED(d3d12_dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&cmd_alloc_))) ||
        FAILED(d3d12_dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, cmd_alloc_.Get(), nullptr, IID_PPV_ARGS(&cmd_list_))))
    {
        Shutdown();
        return false;
    }
    cmd_list_->Close();

    if (FAILED(d3d12_dev_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_)))) {
        Shutdown();
        return false;
    }
    fence_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event_) {
        Shutdown();
        return false;
    }

    // Share DX12 fence with DX11 Device5 for non-blocking GPU Wait() on Channel A
    ComPtr<ID3D11Device5> d3d11_dev5;
    if (SUCCEEDED(d3d11_device->QueryInterface(IID_PPV_ARGS(&d3d11_dev5))) &&
        SUCCEEDED(d3d12_dev_->CreateSharedHandle(fence_.Get(), nullptr, GENERIC_ALL, nullptr, &shared_fence_handle_)) &&
        shared_fence_handle_)
    {
        if (FAILED(d3d11_dev5->OpenSharedFence(shared_fence_handle_, IID_PPV_ARGS(&dx11_fence_)))) {
            dx11_fence_.Reset();
        }
    }

    legacy_pool_mode_ = ShouldUseLegacyDx12Pool();
    if (legacy_pool_mode_) {
        upload_pool_bytes_ = kLegacyUploadPoolBytes;
        latent_pool_bytes_ = kLegacyLatentPoolBytes;
        rgba_pool_bytes_   = kLegacyDecodedRgbaBytes;
        bcn_out_bytes_     = kLegacyBcnOutBytes;
        readback_bytes_    = kLegacyReadbackBytes;
    } else {
        upload_pool_bytes_ = kSlimUploadPoolBytes;
        latent_pool_bytes_ = kSlimLatentPoolBytes;
        rgba_pool_bytes_   = kSlimDecodedRgbaBytes;
        bcn_out_bytes_     = kSlimBcnOutBytes;
        readback_bytes_    = kSlimReadbackBytes;
    }
    activity_seq_.store(0, std::memory_order_relaxed);
    observed_seq_.store(0, std::memory_order_relaxed);
    last_active_frame_.store(0, std::memory_order_relaxed);

    if (!CreateRootSignaturesAndPSOs()) {
        Shutdown();
        return false;
    }
    if (legacy_pool_mode_ && !CreateFixedPool()) {
        Shutdown();
        return false;
    }

    ProbeChannelASupport(d3d11_device, channel_mode);
    libntc_.Init(d3d12_dev_.Get(), libntc_path);

    ready_.store(true, std::memory_order_release);
    VSTC_LOG("DX12", "DX12ComputeBackend online on %ls (ComputeQueue, Mode=%s, PoolAlloc=%u/%uMB, SharedFence=%s, BC7_ChA=%d, BC1_ChA=%d)",
             adesc.Description,
             legacy_pool_mode_ ? "Legacy56" : "Slim24Lazy",
             pool_total_bytes_ / (1024u * 1024u),
             (upload_pool_bytes_ + latent_pool_bytes_ + rgba_pool_bytes_ + bcn_out_bytes_ + readback_bytes_) / (1024u * 1024u),
             dx11_fence_ ? "OK" : "OFF",
             SupportsChannelA(DXGI_FORMAT_BC7_UNORM) ? 1 : 0,
             SupportsChannelA(DXGI_FORMAT_BC1_UNORM) ? 1 : 0);
    return true;
}

void DX12ComputeBackend::Shutdown() {
    ready_.store(false, std::memory_order_release);
    std::lock_guard lock(exec_mutex_);

    if (fence_ && queue_) {
        ++fence_value_;
        if (SUCCEEDED(queue_->Signal(fence_.Get(), fence_value_))) {
            WaitForFenceCPU(fence_value_);
        }
    }

    libntc_.Shutdown();
    channel_a_ok_.fill(false);

    dx11_fence_.Reset();
    if (shared_fence_handle_) {
        ::CloseHandle(shared_fence_handle_);
        shared_fence_handle_ = nullptr;
    }
    if (fence_event_) {
        ::CloseHandle(fence_event_);
        fence_event_ = nullptr;
    }

    decompress_pso_.Reset();
    decompress_rs_.Reset();
    encode_pso_.Reset();
    encode_rs_.Reset();
    downsample_pso_.Reset();
    downsample_rs_.Reset();
    desc_heap_.Reset();
    ts_readback_buf_.Reset();
    ts_query_heap_.Reset();
    readback_buf_.Reset();
    bcn_out_buf_.Reset();
    decoded_rgba_buf_.Reset();
    latent_buf_.Reset();
    upload_buf_.Reset();
    fence_.Reset();
    cmd_list_.Reset();
    cmd_alloc_.Reset();
    queue_.Reset();
    d3d12_dev_.Reset();
    pool_total_bytes_ = 0;
}

bool DX12ComputeBackend::CreateFixedPool() {
    upload_buf_       = CreatePooledBuffer(d3d12_dev_.Get(), D3D12_HEAP_TYPE_UPLOAD,   upload_pool_bytes_, D3D12_RESOURCE_FLAG_NONE,                   D3D12_RESOURCE_STATE_GENERIC_READ);
    latent_buf_       = CreatePooledBuffer(d3d12_dev_.Get(), D3D12_HEAP_TYPE_DEFAULT,  latent_pool_bytes_, D3D12_RESOURCE_FLAG_NONE,                   D3D12_RESOURCE_STATE_COMMON);
    decoded_rgba_buf_ = CreatePooledBuffer(d3d12_dev_.Get(), D3D12_HEAP_TYPE_DEFAULT,  rgba_pool_bytes_,   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bcn_out_buf_      = CreatePooledBuffer(d3d12_dev_.Get(), D3D12_HEAP_TYPE_DEFAULT,  bcn_out_bytes_,     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    readback_buf_     = CreatePooledBuffer(d3d12_dev_.Get(), D3D12_HEAP_TYPE_READBACK, readback_bytes_,    D3D12_RESOURCE_FLAG_NONE,                   D3D12_RESOURCE_STATE_COPY_DEST);

    if (!upload_buf_ || !latent_buf_ || !decoded_rgba_buf_ || !bcn_out_buf_ || !readback_buf_) {
        readback_buf_.Reset();
        bcn_out_buf_.Reset();
        decoded_rgba_buf_.Reset();
        latent_buf_.Reset();
        upload_buf_.Reset();
        pool_total_bytes_ = 0;
        return false;
    }
    pool_total_bytes_ = upload_pool_bytes_ + latent_pool_bytes_ + rgba_pool_bytes_ + bcn_out_bytes_ + readback_bytes_;

    if (!ts_query_heap_) {
        D3D12_QUERY_HEAP_DESC qhd{};
        qhd.Type  = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qhd.Count = 2;
        if (FAILED(d3d12_dev_->CreateQueryHeap(&qhd, IID_PPV_ARGS(&ts_query_heap_))))
            return false;
    }
    if (!ts_readback_buf_) {
        ts_readback_buf_ = CreatePooledBuffer(d3d12_dev_.Get(), D3D12_HEAP_TYPE_READBACK, 64,
                                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!ts_readback_buf_) return false;
    }

    if (!desc_heap_) {
        // Static CBV_SRV_UAV descriptor heap (slots: 0=latent SRV, 1=decoded UAV, 2=decoded SRV, 3=bcn UAV)
        D3D12_DESCRIPTOR_HEAP_DESC dhd{};
        dhd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        dhd.NumDescriptors = 4;
        dhd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d3d12_dev_->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&desc_heap_))))
            return false;
        desc_inc_size_ = d3d12_dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    auto handle_at = [&](UINT idx) -> D3D12_CPU_DESCRIPTOR_HANDLE {
        auto h = desc_heap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * desc_inc_size_;
        return h;
    };

    auto make_raw_srv = [&](ID3D12Resource* res, UINT bytes, UINT slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.ViewDimension          = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Format                 = DXGI_FORMAT_R32_TYPELESS;
        srv.Buffer.NumElements     = bytes / 4u;
        srv.Buffer.Flags           = D3D12_BUFFER_SRV_FLAG_RAW;
        d3d12_dev_->CreateShaderResourceView(res, &srv, handle_at(slot));
    };

    auto make_raw_uav = [&](ID3D12Resource* res, UINT bytes, UINT slot) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.ViewDimension      = D3D12_UAV_DIMENSION_BUFFER;
        uav.Format             = DXGI_FORMAT_R32_TYPELESS;
        uav.Buffer.NumElements = bytes / 4u;
        uav.Buffer.Flags       = D3D12_BUFFER_UAV_FLAG_RAW;
        d3d12_dev_->CreateUnorderedAccessView(res, nullptr, &uav, handle_at(slot));
    };

    make_raw_srv(latent_buf_.Get(),       latent_pool_bytes_, 0);
    make_raw_uav(decoded_rgba_buf_.Get(), rgba_pool_bytes_,   1);
    make_raw_srv(decoded_rgba_buf_.Get(), rgba_pool_bytes_,   2);
    make_raw_uav(bcn_out_buf_.Get(),      bcn_out_bytes_,     3);
    TouchActivity();
    return true;
}

bool DX12ComputeBackend::CreateRootSignaturesAndPSOs() {
    auto build_compute_pipeline = [&](UINT num_consts, const char* hlsl,
                                      ComPtr<ID3D12RootSignature>& out_rs,
                                      ComPtr<ID3D12PipelineState>& out_pso) -> bool
    {
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors                    = 1;
        ranges[0].BaseShaderRegister                = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;

        ranges[1].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors                    = 1;
        ranges[1].BaseShaderRegister                = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = num_consts;

        params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges   = &ranges[0];

        params[2].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges   = &ranges[1];

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 3;
        rsd.pParameters   = params;

        ComPtr<ID3DBlob> sig_blob, sig_err, cs_blob;
        if (FAILED(::D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &sig_err)) ||
            FAILED(d3d12_dev_->CreateRootSignature(0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(&out_rs))))
        {
            return false;
        }
        if (!CompileCS(hlsl, cs_blob)) return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = out_rs.Get();
        pd.CS = {cs_blob->GetBufferPointer(), cs_blob->GetBufferSize()};
        return SUCCEEDED(d3d12_dev_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&out_pso)));
    };

    return build_compute_pipeline(4u, shaders::kDecompressNeuralLatentHLSL, decompress_rs_, decompress_pso_) &&
           build_compute_pipeline(8u, shaders::kEncodeBCnHLSL, encode_rs_, encode_pso_) &&
           build_compute_pipeline(8u, shaders::kDecodeAndDownsampleBCnHLSL, downsample_rs_, downsample_pso_);
}

void DX12ComputeBackend::ProbeChannelASupport(ID3D11Device* d3d11_device, WriteBackChannelMode mode) {
    channel_a_ok_.fill(false);
    if (mode == WriteBackChannelMode::ForceChannelB) {
        VSTC_LOG("DX12", "Channel mode forced to Channel B (Pinned RAM + StagingPool)");
        return;
    }
    if (!dx11_fence_) {
        VSTC_WARN("DX12", "Shared DX11/DX12 Fence unavailable -> Channel B active for all formats");
        return;
    }

    for (size_t i = 0; i < static_cast<size_t>(FormatBucket::Count); ++i) {
        const DXGI_FORMAT fmt = kBucketFormats[i];

        // Query D3D11 capability first so unsupported BC5/BC7 formats avoid triggering E_INVALIDARG in Debug Layer.
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 sup2{};
        sup2.InFormat = fmt;
        if (FAILED(d3d11_device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &sup2, sizeof(sup2))) ||
            (sup2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_SHAREABLE) == 0)
        {
            continue;
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width            = 64;
        td.Height           = 64;
        td.MipLevels        = 2;
        td.ArraySize        = 1;
        td.Format           = fmt;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags        = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

        ComPtr<ID3D11Texture2D> d11_tex;
        if (FAILED(d3d11_device->CreateTexture2D(&td, nullptr, &d11_tex)) || !d11_tex)
            continue;

        ComPtr<IDXGIResource1> dxgi_res;
        if (FAILED(d11_tex.As(&dxgi_res))) continue;

        HANDLE h_nt = nullptr;
        if (FAILED(dxgi_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                nullptr, &h_nt)) || !h_nt)
        {
            continue;
        }

        ComPtr<ID3D12Resource> d12_res;
        const HRESULT hr = d3d12_dev_->OpenSharedHandle(h_nt, IID_PPV_ARGS(&d12_res));
        ::CloseHandle(h_nt);

        if (SUCCEEDED(hr) && d12_res) {
            channel_a_ok_[i] = true;
        }
    }
}

bool DX12ComputeBackend::SupportsChannelA(DXGI_FORMAT fmt) const noexcept {
    if (!ready_.load(std::memory_order_acquire) || !dx11_fence_) return false;
    const int b = ToFormatBucket(fmt);
    return (b >= 0) ? channel_a_ok_[static_cast<size_t>(b)] : false;
}

void DX12ComputeBackend::WaitForFenceCPU(uint64_t val) {
    if (!fence_ || fence_->GetCompletedValue() >= val) return;
    if (SUCCEEDED(fence_->SetEventOnCompletion(val, fence_event_))) {
        ::WaitForSingleObject(fence_event_, INFINITE);
    }
}

uint64_t DX12ComputeBackend::IdleFrames(uint64_t current_frame) noexcept {
    if (pool_total_bytes_ == 0 || !ready_.load(std::memory_order_acquire)) {
        last_active_frame_.store(current_frame, std::memory_order_relaxed);
        observed_seq_.store(activity_seq_.load(std::memory_order_acquire), std::memory_order_relaxed);
        return 0;
    }
    const uint64_t seq = activity_seq_.load(std::memory_order_acquire);
    if (observed_seq_.load(std::memory_order_relaxed) != seq) {
        observed_seq_.store(seq, std::memory_order_relaxed);
        last_active_frame_.store(current_frame, std::memory_order_relaxed);
        return 0;
    }
    const uint64_t prev = last_active_frame_.load(std::memory_order_relaxed);
    if (prev == 0) {
        last_active_frame_.store(current_frame, std::memory_order_relaxed);
        return 0;
    }
    return (current_frame >= prev) ? (current_frame - prev) : 0;
}

bool DX12ComputeBackend::ReleasePoolIfIdle() {
    if (!ready_.load(std::memory_order_acquire)) return false;
    std::unique_lock lock(exec_mutex_, std::try_to_lock);
    if (!lock.owns_lock() || pool_total_bytes_ == 0) return false;

    if (fence_ && queue_) {
        ++fence_value_;
        if (SUCCEEDED(queue_->Signal(fence_.Get(), fence_value_))) {
            WaitForFenceCPU(fence_value_);
        }
    }

    readback_buf_.Reset();
    bcn_out_buf_.Reset();
    decoded_rgba_buf_.Reset();
    latent_buf_.Reset();
    upload_buf_.Reset();
    pool_total_bytes_ = 0;
    observed_seq_.store(activity_seq_.load(std::memory_order_acquire), std::memory_order_relaxed);
    last_active_frame_.store(0, std::memory_order_relaxed);
    return true;
}

bool DX12ComputeBackend::EncodeOffline(
    DXGI_FORMAT           fmt,
    uint32_t              width,
    uint32_t              height,
    const uint8_t*        mip0_bcn,
    uint32_t              mip0_bytes,
    std::vector<uint8_t>& out_payload)
{
    std::vector<uint8_t> rgba;
    if (!DecodeBCnToRGBA8(fmt, width, height, mip0_bcn, mip0_bytes, rgba))
        return false;
    return CompressRGBA8ToNeuralLatent(width, height, rgba.data(), out_payload);
}

ColdDecodeResult DX12ComputeBackend::DecodeToBCn(
    const ColdDecodeRequest& req,
    uint8_t*                 host_dst,
    uint32_t                 host_dst_capacity)
{
    ColdDecodeResult res{};
    if (!ready_.load(std::memory_order_acquire) || !req.payload || req.payload_size == 0)
        return res;
    if (!bcn::IsSupportedBCn(req.format) || req.width == 0 || req.height == 0)
        return res;

    const uint32_t target_bytes = bcn::SliceSize(req.format, req.width, req.height);
    if (target_bytes == 0) return res;

    // 1. LZ4 fallback entries inside .ntcpak can decompress directly to host_dst (or CPU -> GPU)
    if (req.codec_id == ColdCodecId::Lz4RawBCn) {
        if (host_dst && host_dst_capacity >= target_bytes) {
            const int dec = ::LZ4_decompress_safe(
                reinterpret_cast<const char*>(req.payload),
                reinterpret_cast<char*>(host_dst),
                static_cast<int>(req.payload_size),
                static_cast<int>(target_bytes));
            if (dec == static_cast<int>(target_bytes)) {
                res.success = true;
                res.used_channel_a = false;
                res.bytes_written = target_bytes;
                return res;
            }
        }
        return res;
    }

    std::lock_guard lock(exec_mutex_);
    TouchActivity();

    if (pool_total_bytes_ == 0 && !CreateFixedPool()) {
        return res;
    }

    // 2. Optional official libntc `.ntc` container dispatch
    if (req.codec_id == ColdCodecId::NvidiaRtxNtc) {
        // Channel A resource target if available; if libntc adapter handles pass return early.
        if (libntc_.IsAvailable()) {
            // Note: full libntc stream decoding populates shared/pooled resource directly when wired.
            return res;
        }
        return res;
    }

    if (req.codec_id != ColdCodecId::VstcNeuralLatent) {
        return res;
    }

    // 3. Unpack VNL1 latent + MLP weights into scratch & upload once to GPU latent pool
    VnlGpuHeader vnl_hdr{};
    if (!UnpackNeuralLatentToGpuBlob(req.payload, req.payload_size, cpu_unpack_scratch_, vnl_hdr)) {
        return res;
    }
    if (vnl_hdr.width != req.width || vnl_hdr.height != req.height ||
        cpu_unpack_scratch_.size() > latent_pool_bytes_)
    {
        return res;
    }

    ComPtr<ID3D12Resource> channel_a_res;
    const bool try_channel_a =
        (req.shared_dst_tex != nullptr) &&
        (req.shared_tex_handle != nullptr) &&
        SupportsChannelA(req.format);

    if (try_channel_a) {
        if (FAILED(d3d12_dev_->OpenSharedHandle(req.shared_tex_handle, IID_PPV_ARGS(&channel_a_res))) ||
            !channel_a_res)
        {
            channel_a_res.Reset();
        }
    }
    const bool use_channel_a = (channel_a_res != nullptr);
    if (!use_channel_a && (!host_dst || host_dst_capacity < target_bytes)) {
        return res;
    }

    // Determine vertical strip height aligned to 4 rows inside pooled scratch limits.
    // In slim mode, further cap per-submit pixel count to ~512K px so every GPU submit stays <= 1.5 ms.
    const uint32_t max_rows_rgba  = (rgba_pool_bytes_ / (req.width * 4u)) & ~3u;
    const uint32_t block_bytes    = bcn::BlockByteSize(req.format);
    const uint32_t bx             = bcn::BlockCountX(req.width);
    const uint32_t compact_pitch  = bx * block_bytes;
    const uint32_t d12_row_pitch  = AlignUp(compact_pitch, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    const uint32_t max_block_rows = std::max(1u, std::min(bcn_out_bytes_, readback_bytes_) / d12_row_pitch);
    uint32_t strip_max_h          = std::max(4u, std::min(max_rows_rgba, max_block_rows * 4u));
    if (!legacy_pool_mode_) {
        const uint32_t max_rows_slice = std::max(4u, ((512u * 1024u) / req.width) & ~3u);
        strip_max_h = std::max(4u, std::min(strip_max_h, max_rows_slice));
    }

    LARGE_INTEGER qpc_start{};
    ::QueryPerformanceCounter(&qpc_start);

    auto gpu_handle = [&](UINT slot) -> D3D12_GPU_DESCRIPTOR_HANDLE {
        auto h = desc_heap_->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(slot) * desc_inc_size_;
        return h;
    };

    const uint32_t total_vnl = static_cast<uint32_t>(cpu_unpack_scratch_.size());
    bool vnl_uploaded_inline = false;
    ID3D12DescriptorHeap* heaps[] = {desc_heap_.Get()};

    if (total_vnl <= upload_pool_bytes_) {
        void* up_mapped = nullptr;
        D3D12_RANGE zero_read{0, 0};
        if (FAILED(upload_buf_->Map(0, &zero_read, &up_mapped)) || !up_mapped) {
            return res;
        }
        std::memcpy(up_mapped, cpu_unpack_scratch_.data(), total_vnl);
        D3D12_RANGE written_range{0, total_vnl};
        upload_buf_->Unmap(0, &written_range);

        if (FAILED(cmd_alloc_->Reset()) || FAILED(cmd_list_->Reset(cmd_alloc_.Get(), nullptr))) {
            return res;
        }
        cmd_list_->SetDescriptorHeaps(1, heaps);
        cmd_list_->EndQuery(ts_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);

        auto b0 = TransitionBarrier(latent_buf_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd_list_->ResourceBarrier(1, &b0);
        cmd_list_->CopyBufferRegion(latent_buf_.Get(), 0, upload_buf_.Get(), 0, total_vnl);
        auto b1 = TransitionBarrier(latent_buf_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd_list_->ResourceBarrier(1, &b1);
        vnl_uploaded_inline = true;
    } else {
        for (uint32_t off = 0; off < total_vnl; ) {
            const uint32_t chunk = std::min(upload_pool_bytes_, total_vnl - off);
            void* up_mapped = nullptr;
            D3D12_RANGE zero_read{0, 0};
            if (FAILED(upload_buf_->Map(0, &zero_read, &up_mapped)) || !up_mapped) {
                return res;
            }
            std::memcpy(up_mapped, cpu_unpack_scratch_.data() + off, chunk);
            D3D12_RANGE written_range{0, chunk};
            upload_buf_->Unmap(0, &written_range);

            if (FAILED(cmd_alloc_->Reset()) || FAILED(cmd_list_->Reset(cmd_alloc_.Get(), nullptr))) {
                return res;
            }
            const bool last_chunk = (off + chunk >= total_vnl);
            auto b0 = TransitionBarrier(latent_buf_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            cmd_list_->ResourceBarrier(1, &b0);
            cmd_list_->CopyBufferRegion(latent_buf_.Get(), off, upload_buf_.Get(), 0, chunk);
            auto b1 = TransitionBarrier(
                latent_buf_.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST,
                last_chunk ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON);
            cmd_list_->ResourceBarrier(1, &b1);
            if (FAILED(cmd_list_->Close())) return res;
            ID3D12CommandList* lists[] = {cmd_list_.Get()};
            queue_->ExecuteCommandLists(1, lists);
            ++fence_value_;
            if (FAILED(queue_->Signal(fence_.Get(), fence_value_))) return res;
            WaitForFenceCPU(fence_value_);
            off += chunk;
        }
    }

    if (use_channel_a && vnl_uploaded_inline) {
        D3D12_RESOURCE_BARRIER rb{};
        rb.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rb.Transition.pResource   = channel_a_res.Get();
        rb.Transition.Subresource = 0;
        rb.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        rb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        cmd_list_->ResourceBarrier(1, &rb);
    }

    uint32_t is_snorm = 0;
    const uint32_t fmt_kind = FormatKindForDXGI(req.format, is_snorm);

    // Execute strips: in slim mode, capped <= 512K pixels per submit
    uint64_t accumulated_gpu_ticks = 0;
    uint64_t max_strip_ticks = 0;
    for (uint32_t strip_y = 0; strip_y < req.height; strip_y += strip_max_h) {
        const uint32_t strip_h = std::min(strip_max_h, req.height - strip_y);
        const uint32_t by      = bcn::BlockCountY(strip_h);

        if (strip_y > 0 || !vnl_uploaded_inline) {
            if (FAILED(cmd_alloc_->Reset()) || FAILED(cmd_list_->Reset(cmd_alloc_.Get(), nullptr))) {
                return res;
            }
            cmd_list_->SetDescriptorHeaps(1, heaps);
            cmd_list_->EndQuery(ts_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            if (strip_y == 0 && use_channel_a) {
                D3D12_RESOURCE_BARRIER rb{};
                rb.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                rb.Transition.pResource   = channel_a_res.Get();
                rb.Transition.Subresource = 0;
                rb.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                rb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                cmd_list_->ResourceBarrier(1, &rb);
            }
        }

        // Pass 1: Neural Latent Decode -> decoded_rgba_buf_ (UAV)
        cmd_list_->SetComputeRootSignature(decompress_rs_.Get());
        cmd_list_->SetPipelineState(decompress_pso_.Get());
        const uint32_t dec_consts[4] = {strip_y, strip_h, req.width, req.height};
        cmd_list_->SetComputeRoot32BitConstants(0, 4, dec_consts, 0);
        cmd_list_->SetComputeRootDescriptorTable(1, gpu_handle(0));
        cmd_list_->SetComputeRootDescriptorTable(2, gpu_handle(1));
        cmd_list_->Dispatch((req.width + 7u) / 8u, (strip_h + 7u) / 8u, 1u);

        {
            D3D12_RESOURCE_BARRIER bar[2] = {
                UavBarrier(decoded_rgba_buf_.Get()),
                TransitionBarrier(decoded_rgba_buf_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            };
            cmd_list_->ResourceBarrier(2, bar);
        }

        // Pass 2: Fast GPU BCn Encoder -> bcn_out_buf_ (UAV)
        cmd_list_->SetComputeRootSignature(encode_rs_.Get());
        cmd_list_->SetPipelineState(encode_pso_.Get());
        const uint32_t enc_consts[8] = {req.width, strip_h, bx, by, d12_row_pitch, fmt_kind, is_snorm, 0u};
        cmd_list_->SetComputeRoot32BitConstants(0, 8, enc_consts, 0);
        cmd_list_->SetComputeRootDescriptorTable(1, gpu_handle(2));
        cmd_list_->SetComputeRootDescriptorTable(2, gpu_handle(3));
        cmd_list_->Dispatch((bx + 7u) / 8u, (by + 7u) / 8u, 1u);

        {
            D3D12_RESOURCE_BARRIER bar[2] = {
                UavBarrier(bcn_out_buf_.Get()),
                TransitionBarrier(bcn_out_buf_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)
            };
            cmd_list_->ResourceBarrier(2, bar);
        }

        const uint32_t copy_bytes = by * d12_row_pitch;
        if (use_channel_a) {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource        = channel_a_res.Get();
            dst_loc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = 0;

            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource                          = bcn_out_buf_.Get();
            src_loc.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint.Offset             = 0;
            src_loc.PlacedFootprint.Footprint.Format   = req.format;
            src_loc.PlacedFootprint.Footprint.Width    = req.width;
            src_loc.PlacedFootprint.Footprint.Height   = strip_h;
            src_loc.PlacedFootprint.Footprint.Depth    = 1;
            src_loc.PlacedFootprint.Footprint.RowPitch = d12_row_pitch;

            D3D12_BOX src_box{0u, 0u, 0u, req.width, strip_h, 1u};
            cmd_list_->CopyTextureRegion(&dst_loc, 0u, strip_y, 0u, &src_loc, &src_box);
        } else {
            cmd_list_->CopyBufferRegion(readback_buf_.Get(), 0u, bcn_out_buf_.Get(), 0u, copy_bytes);
        }

        const bool is_last_strip = (strip_y + strip_h >= req.height);
        const D3D12_RESOURCE_STATES post_strip_state = is_last_strip
            ? D3D12_RESOURCE_STATE_COMMON
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        // Restore pooled buffers for next strip, or return cleanly to COMMON after final strip
        {
            D3D12_RESOURCE_BARRIER restore[2] = {
                TransitionBarrier(bcn_out_buf_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, post_strip_state),
                TransitionBarrier(decoded_rgba_buf_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, post_strip_state)
            };
            cmd_list_->ResourceBarrier(2, restore);
        }

        if (is_last_strip) {
            auto bl = TransitionBarrier(latent_buf_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            cmd_list_->ResourceBarrier(1, &bl);
            if (use_channel_a) {
                D3D12_RESOURCE_BARRIER rb{};
                rb.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                rb.Transition.pResource   = channel_a_res.Get();
                rb.Transition.Subresource = 0;
                rb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                rb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                cmd_list_->ResourceBarrier(1, &rb);
            }
        }

        cmd_list_->EndQuery(ts_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        cmd_list_->ResolveQueryData(ts_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, ts_readback_buf_.Get(), 0);

        if (FAILED(cmd_list_->Close())) return res;
        ID3D12CommandList* lists[] = {cmd_list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        ++fence_value_;
        if (FAILED(queue_->Signal(fence_.Get(), fence_value_))) return res;

        // Wait on CPU for readback strips (Channel B), multi-strip intermediate handoffs, OR final timestamp sample.
        // On single-pass Channel A we wait briefly / return shared fence_value for DX11 GPU Wait()!
        if (!use_channel_a || !is_last_strip) {
            WaitForFenceCPU(fence_value_);
            uint64_t* ts_ptr = nullptr;
            D3D12_RANGE ts_r{0, 16};
            if (SUCCEEDED(ts_readback_buf_->Map(0, &ts_r, reinterpret_cast<void**>(&ts_ptr))) && ts_ptr) {
                if (ts_ptr[1] >= ts_ptr[0]) {
                    const uint64_t dt = ts_ptr[1] - ts_ptr[0];
                    accumulated_gpu_ticks += dt;
                    max_strip_ticks = std::max(max_strip_ticks, dt);
                }
                D3D12_RANGE empty{0, 0};
                ts_readback_buf_->Unmap(0, &empty);
            }
        }

        if (!use_channel_a) {
            uint8_t* rb_ptr = nullptr;
            D3D12_RANGE rb_range{0, copy_bytes};
            if (FAILED(readback_buf_->Map(0, &rb_range, reinterpret_cast<void**>(&rb_ptr))) || !rb_ptr)
                return res;

            const uint32_t start_block_y = strip_y / 4u;
            uint8_t* dst_strip = host_dst + static_cast<std::size_t>(start_block_y) * compact_pitch;
            if (d12_row_pitch == compact_pitch) {
                std::memcpy(dst_strip, rb_ptr, static_cast<std::size_t>(by) * compact_pitch);
            } else {
                for (uint32_t r = 0; r < by; ++r) {
                    std::memcpy(dst_strip + static_cast<std::size_t>(r) * compact_pitch,
                                rb_ptr    + static_cast<std::size_t>(r) * d12_row_pitch,
                                compact_pitch);
                }
            }
            D3D12_RANGE empty{0, 0};
            readback_buf_->Unmap(0, &empty);
        }
    }

    // For single-pass Channel A, don't hold DX12 pool unlocked while GPU might still execute:
    // wait on DX12 worker fence OR record GPU timestamp cleanly (worker thread is off render thread,
    // wait is sub-millisecond and guarantees pooled buffers are 100% safe for next request!).
    if (use_channel_a) {
        WaitForFenceCPU(fence_value_);
        uint64_t* ts_ptr = nullptr;
        D3D12_RANGE ts_r{0, 16};
        if (SUCCEEDED(ts_readback_buf_->Map(0, &ts_r, reinterpret_cast<void**>(&ts_ptr))) && ts_ptr) {
            if (ts_ptr[1] >= ts_ptr[0]) {
                const uint64_t dt = ts_ptr[1] - ts_ptr[0];
                accumulated_gpu_ticks += dt;
                max_strip_ticks = std::max(max_strip_ticks, dt);
            }
            D3D12_RANGE empty{0, 0};
            ts_readback_buf_->Unmap(0, &empty);
        }
    }

    TouchActivity();

    double gpu_ms = static_cast<double>(accumulated_gpu_ticks) * 1000.0 / static_cast<double>(ts_freq_);
    double max_sub_ms = static_cast<double>(max_strip_ticks) * 1000.0 / static_cast<double>(ts_freq_);
    if (gpu_ms <= 0.0) {
        gpu_ms = QueryMillisSince(qpc_start);
        max_sub_ms = gpu_ms;
    }

    res.success        = true;
    res.used_channel_a = use_channel_a;
    res.fence_value    = fence_value_;
    res.gpu_elapsed_ms = static_cast<float>(gpu_ms);
    res.max_submit_ms  = static_cast<float>(max_sub_ms);
    res.bytes_written  = target_bytes;
    return res;
}

bool DX12ComputeBackend::DownsampleBCnMip(
    DXGI_FORMAT           fmt,
    uint32_t              src_w,
    uint32_t              src_h,
    uint32_t              low_w,
    uint32_t              low_h,
    uint32_t              div_shift,
    const uint8_t*        src_bcn,
    uint32_t              src_bytes,
    std::vector<uint8_t>& out_low_bcn,
    float*                out_gpu_ms)
{
    if (out_gpu_ms) *out_gpu_ms = 0.0f;
    if (!ready_.load(std::memory_order_acquire) || !src_bcn) return false;
    if (!bcn::IsSupportedBCn(fmt) || (div_shift != 1u && div_shift != 2u)) return false;
    if (src_w < 8u || src_h < 8u || (src_w >> div_shift) != low_w || (src_h >> div_shift) != low_h)
        return false;
    if ((low_w & 3u) != 0u || (low_h & 3u) != 0u) return false;

    const uint32_t expected_src = bcn::SliceSize(fmt, src_w, src_h);
    const uint32_t expected_low = bcn::SliceSize(fmt, low_w, low_h);
    if (expected_src == 0u || expected_low == 0u || src_bytes < expected_src) return false;

    std::lock_guard lock(exec_mutex_);
    if (!ready_.load(std::memory_order_acquire)) return false;
    TouchActivity();
    if (pool_total_bytes_ == 0 && !CreateFixedPool()) return false;
    if (!downsample_pso_ || !encode_pso_) return false;

    LARGE_INTEGER qpc_start{};
    ::QueryPerformanceCounter(&qpc_start);

    const uint32_t block_bytes       = bcn::BlockByteSize(fmt);
    const uint32_t src_bx            = bcn::BlockCountX(src_w);
    const uint32_t src_compact_pitch = src_bx * block_bytes;
    const uint32_t out_bx            = bcn::BlockCountX(low_w);
    const uint32_t total_out_by      = bcn::BlockCountY(low_h);
    const uint32_t out_compact_pitch = out_bx * block_bytes;
    const uint32_t d12_out_row_pitch = AlignUp(out_compact_pitch, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);

    const uint32_t src_by_per_out_by = (1u << div_shift);
    const uint32_t src_strip_unit    = src_by_per_out_by * src_compact_pitch;
    if (src_strip_unit > latent_pool_bytes_ || src_strip_unit > upload_pool_bytes_ ||
        (16u * low_w) > rgba_pool_bytes_ || d12_out_row_pitch > bcn_out_bytes_ || d12_out_row_pitch > readback_bytes_)
    {
        return false;
    }

    const uint32_t max_by_up   = upload_pool_bytes_ / src_strip_unit;
    const uint32_t max_by_src  = latent_pool_bytes_ / src_strip_unit;
    const uint32_t max_by_rgba = rgba_pool_bytes_ / (16u * low_w);
    const uint32_t max_by_out  = std::min(bcn_out_bytes_, readback_bytes_) / d12_out_row_pitch;
    uint32_t       max_out_by  = std::max(1u, std::min({max_by_up, max_by_src, max_by_rgba, max_by_out}));
    if (!legacy_pool_mode_) {
        const uint32_t max_by_px = std::max(1u, (512u * 1024u) / (low_w * 4u));
        max_out_by = std::max(1u, std::min(max_out_by, max_by_px));
    }

    out_low_bcn.resize(expected_low);

    auto gpu_handle = [&](UINT slot) -> D3D12_GPU_DESCRIPTOR_HANDLE {
        auto h = desc_heap_->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(slot) * desc_inc_size_;
        return h;
    };

    uint32_t is_snorm = 0u;
    const uint32_t fmt_kind = FormatKindForDXGI(fmt, is_snorm);
    uint64_t accumulated_gpu_ticks = 0;

    for (uint32_t out_by_done = 0; out_by_done < total_out_by; ) {
        const uint32_t strip_out_by   = std::min(max_out_by, total_out_by - out_by_done);
        const uint32_t strip_out_h    = strip_out_by * 4u;
        const uint32_t src_strip_by   = strip_out_by * src_by_per_out_by;
        const uint32_t src_strip_bytes = src_strip_by * src_compact_pitch;
        const uint32_t src_byte_off   = (out_by_done * src_by_per_out_by) * src_compact_pitch;

        void* up_mapped = nullptr;
        D3D12_RANGE zero_read{0, 0};
        if (FAILED(upload_buf_->Map(0, &zero_read, &up_mapped)) || !up_mapped) {
            return false;
        }
        std::memcpy(up_mapped, src_bcn + src_byte_off, src_strip_bytes);
        D3D12_RANGE written_range{0, src_strip_bytes};
        upload_buf_->Unmap(0, &written_range);

        if (FAILED(cmd_alloc_->Reset()) || FAILED(cmd_list_->Reset(cmd_alloc_.Get(), nullptr))) {
            return false;
        }

        ID3D12DescriptorHeap* heaps[] = {desc_heap_.Get()};
        cmd_list_->SetDescriptorHeaps(1, heaps);
        cmd_list_->EndQuery(ts_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);

        {
            D3D12_RESOURCE_BARRIER up_bar = TransitionBarrier(
                latent_buf_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            cmd_list_->ResourceBarrier(1, &up_bar);
            cmd_list_->CopyBufferRegion(latent_buf_.Get(), 0, upload_buf_.Get(), 0, src_strip_bytes);
            D3D12_RESOURCE_BARRIER pre[2] = {
                TransitionBarrier(latent_buf_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                TransitionBarrier(decoded_rgba_buf_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            };
            cmd_list_->ResourceBarrier(2, pre);
        }

        // Pass 1: Decode raw BCn strip + box-filter downsample into decoded_rgba_buf_
        cmd_list_->SetComputeRootSignature(downsample_rs_.Get());
        cmd_list_->SetPipelineState(downsample_pso_.Get());
        const uint32_t ds_consts[8] = {
            low_w, strip_out_h, src_bx, src_compact_pitch, fmt_kind, is_snorm, div_shift, 0u
        };
        cmd_list_->SetComputeRoot32BitConstants(0, 8, ds_consts, 0);
        cmd_list_->SetComputeRootDescriptorTable(1, gpu_handle(0));
        cmd_list_->SetComputeRootDescriptorTable(2, gpu_handle(1));
        cmd_list_->Dispatch((low_w + 7u) / 8u, (strip_out_h + 7u) / 8u, 1u);

        {
            D3D12_RESOURCE_BARRIER mid[3] = {
                UavBarrier(decoded_rgba_buf_.Get()),
                TransitionBarrier(decoded_rgba_buf_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                TransitionBarrier(bcn_out_buf_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            };
            cmd_list_->ResourceBarrier(3, mid);
        }

        // Pass 2: Fast GPU BCn re-encode of downsampled RGBA8 strip
        cmd_list_->SetComputeRootSignature(encode_rs_.Get());
        cmd_list_->SetPipelineState(encode_pso_.Get());
        const uint32_t enc_consts[8] = {
            low_w, strip_out_h, out_bx, strip_out_by, d12_out_row_pitch, fmt_kind, is_snorm, 0u
        };
        cmd_list_->SetComputeRoot32BitConstants(0, 8, enc_consts, 0);
        cmd_list_->SetComputeRootDescriptorTable(1, gpu_handle(2));
        cmd_list_->SetComputeRootDescriptorTable(2, gpu_handle(3));
        cmd_list_->Dispatch((out_bx + 7u) / 8u, (strip_out_by + 7u) / 8u, 1u);

        {
            D3D12_RESOURCE_BARRIER post_enc[2] = {
                UavBarrier(bcn_out_buf_.Get()),
                TransitionBarrier(bcn_out_buf_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)
            };
            cmd_list_->ResourceBarrier(2, post_enc);
        }

        const uint32_t copy_bytes = strip_out_by * d12_out_row_pitch;
        cmd_list_->CopyBufferRegion(readback_buf_.Get(), 0, bcn_out_buf_.Get(), 0, copy_bytes);

        {
            D3D12_RESOURCE_BARRIER reset_bar[3] = {
                TransitionBarrier(bcn_out_buf_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                TransitionBarrier(decoded_rgba_buf_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
                TransitionBarrier(latent_buf_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
            };
            cmd_list_->ResourceBarrier(3, reset_bar);
        }

        cmd_list_->EndQuery(ts_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        cmd_list_->ResolveQueryData(ts_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, ts_readback_buf_.Get(), 0);

        if (FAILED(cmd_list_->Close())) return false;
        ID3D12CommandList* lists[] = {cmd_list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        ++fence_value_;
        if (FAILED(queue_->Signal(fence_.Get(), fence_value_))) return false;
        WaitForFenceCPU(fence_value_);

        uint64_t* ts_ptr = nullptr;
        D3D12_RANGE ts_r{0, 16};
        if (SUCCEEDED(ts_readback_buf_->Map(0, &ts_r, reinterpret_cast<void**>(&ts_ptr))) && ts_ptr) {
            if (ts_ptr[1] >= ts_ptr[0]) accumulated_gpu_ticks += (ts_ptr[1] - ts_ptr[0]);
            D3D12_RANGE empty{0, 0};
            ts_readback_buf_->Unmap(0, &empty);
        }

        uint8_t* rb_ptr = nullptr;
        D3D12_RANGE rb_r{0, copy_bytes};
        if (FAILED(readback_buf_->Map(0, &rb_r, reinterpret_cast<void**>(&rb_ptr))) || !rb_ptr) {
            return false;
        }
        uint8_t* dst_strip = out_low_bcn.data() + static_cast<std::size_t>(out_by_done) * out_compact_pitch;
        if (d12_out_row_pitch == out_compact_pitch) {
            std::memcpy(dst_strip, rb_ptr, static_cast<std::size_t>(strip_out_by) * out_compact_pitch);
        } else {
            for (uint32_t r = 0; r < strip_out_by; ++r) {
                std::memcpy(dst_strip + static_cast<std::size_t>(r) * out_compact_pitch,
                            rb_ptr    + static_cast<std::size_t>(r) * d12_out_row_pitch,
                            out_compact_pitch);
            }
        }
        D3D12_RANGE empty{0, 0};
        readback_buf_->Unmap(0, &empty);

        out_by_done += strip_out_by;
    }

    if (out_gpu_ms) {
        double ms = static_cast<double>(accumulated_gpu_ticks) * 1000.0 / static_cast<double>(ts_freq_);
        if (ms <= 0.0) {
            ms = QueryMillisSince(qpc_start);
        }
        *out_gpu_ms = static_cast<float>(ms);
    }
    TouchActivity();
    return true;
}

} // namespace vstc
