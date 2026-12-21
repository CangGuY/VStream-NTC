// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  ID3D11Device COM proxy implementation
// ═══════════════════════════════════════════════════════════════════
#include "proxy/device_proxy.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include <dxgi1_5.h>
#include <d3d10.h>
#include <d3d11_4.h>

#include "core/bcn_utils.h"
#include "core/managed_texture.h"
#include "core/vstc_core.h"
#include "core/vstc_log.h"
#include "hash/texture_fingerprint.h"
#include "proxy/context_proxy.h"
#include "proxy/texture2d_proxy.h"
#include "streaming/lz4_cache.h"

namespace vstc {

namespace {

// Copy a potentially pitch-padded initial subresource into a tightly packed BCn buffer.
void CompactSubresource(
    const D3D11_SUBRESOURCE_DATA& src,
    DXGI_FORMAT                   fmt,
    uint32_t                      width,
    uint32_t                      height,
    std::vector<uint8_t>&         out_buf,
    uint32_t&                     out_pitch)
{
    const uint32_t compact_pitch = bcn::RowPitch(fmt, width);
    const uint32_t block_rows    = bcn::BlockCountY(height);
    out_pitch = compact_pitch;
    out_buf.resize(static_cast<std::size_t>(compact_pitch) * block_rows);

    const auto* src_bytes = static_cast<const uint8_t*>(src.pSysMem);
    const uint32_t src_pitch = (src.SysMemPitch > 0) ? src.SysMemPitch : compact_pitch;

    for (uint32_t r = 0; r < block_rows; ++r) {
        std::memcpy(out_buf.data() + static_cast<std::size_t>(r) * compact_pitch,
                    src_bytes      + static_cast<std::size_t>(r) * src_pitch,
                    compact_pitch);
    }
}

// Adjust an explicit SRV description from the game's full mip space to tex_low's Mip 1..N-1 space.
D3D11_SHADER_RESOURCE_VIEW_DESC AdjustSRVDescForTexLow(
    const D3D11_SHADER_RESOURCE_VIEW_DESC& orig_srv,
    uint32_t                               orig_mip_levels) noexcept
{
    D3D11_SHADER_RESOURCE_VIEW_DESC low = orig_srv;
    const uint32_t low_mips = (orig_mip_levels > 1u) ? (orig_mip_levels - 1u) : 1u;

    auto adjust_mip_range = [&](UINT& most_detailed, UINT& mip_levels) {
        const UINT orig_most = most_detailed;
        if (orig_most == 0u) {
            most_detailed = 0u;
            if (mip_levels != static_cast<UINT>(-1)) {
                mip_levels = (mip_levels > 1u)
                    ? std::min<UINT>(mip_levels - 1u, low_mips)
                    : 1u;
            }
        } else {
            most_detailed = std::min<UINT>(orig_most - 1u, low_mips - 1u);
            if (mip_levels != static_cast<UINT>(-1)) {
                const UINT avail = low_mips - most_detailed;
                mip_levels = std::min<UINT>(mip_levels, avail);
            }
        }
    };

    if (low.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
        adjust_mip_range(low.Texture2D.MostDetailedMip, low.Texture2D.MipLevels);
    } else if (low.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
        adjust_mip_range(low.Texture2DArray.MostDetailedMip, low.Texture2DArray.MipLevels);
    }
    return low;
}

struct ScopedAtomicCounter {
    std::atomic<uint32_t>* ctr = nullptr;
    explicit ScopedAtomicCounter(std::atomic<uint32_t>* c) noexcept : ctr(c) {
        if (ctr) ctr->fetch_add(1, std::memory_order_relaxed);
    }
    ~ScopedAtomicCounter() noexcept {
        if (ctr) ctr->fetch_sub(1, std::memory_order_relaxed);
    }
    ScopedAtomicCounter(const ScopedAtomicCounter&) = delete;
    ScopedAtomicCounter& operator=(const ScopedAtomicCounter&) = delete;
};

} // namespace

DeviceProxy::DeviceProxy(ID3D11Device* real, VSTCCore* core)
    : real_(real)
    , core_(core)
{
    if (real_) {
        real_->AddRef();
        real_->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&real1_));
        real_->QueryInterface(__uuidof(ID3D11Device2), reinterpret_cast<void**>(&real2_));
        real_->QueryInterface(__uuidof(ID3D11Device3), reinterpret_cast<void**>(&real3_));
        real_->QueryInterface(__uuidof(ID3D11Device4), reinterpret_cast<void**>(&real4_));
        real_->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&real5_));
    }
    if (core_) {
        core_->SetDeviceProxy(this);
        core_->OnProxyCreated();
    }
}

DeviceProxy::~DeviceProxy() {
    if (core_) {
        core_->SetDeviceProxy(nullptr);
        core_->OnProxyDestroyed();
    }
    if (real5_) { real5_->Release(); real5_ = nullptr; }
    if (real4_) { real4_->Release(); real4_ = nullptr; }
    if (real3_) { real3_->Release(); real3_ = nullptr; }
    if (real2_) { real2_->Release(); real2_ = nullptr; }
    if (real1_) { real1_->Release(); real1_ = nullptr; }
    if (real_) {
        real_->Release();
        real_ = nullptr;
    }
}

// ── IUnknown ──────────────────────────────────────────────────────

HRESULT STDMETHODCALLTYPE DeviceProxy::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device)) {
        AddRef();
        *ppv = static_cast<ID3D11Device*>(this);
        return S_OK;
    }
    if (riid == __uuidof(ID3D11Device1)) {
        if (!real1_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef(); *ppv = static_cast<ID3D11Device1*>(this); return S_OK;
    }
    if (riid == __uuidof(ID3D11Device2)) {
        if (!real2_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef(); *ppv = static_cast<ID3D11Device2*>(this); return S_OK;
    }
    if (riid == __uuidof(ID3D11Device3)) {
        if (!real3_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef(); *ppv = static_cast<ID3D11Device3*>(this); return S_OK;
    }
    if (riid == __uuidof(ID3D11Device4)) {
        if (!real4_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef(); *ppv = static_cast<ID3D11Device4*>(this); return S_OK;
    }
    if (riid == __uuidof(ID3D11Device5)) {
        if (!real5_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef(); *ppv = static_cast<ID3D11Device5*>(this); return S_OK;
    }

    // DXGI device, multithread, debug, and video interfaces forward cleanly to the real device.
    if (riid == __uuidof(IDXGIDevice)       ||
        riid == __uuidof(IDXGIDevice1)      ||
        riid == __uuidof(IDXGIDevice2)      ||
        riid == __uuidof(IDXGIDevice3)      ||
        riid == __uuidof(IDXGIDevice4)      ||
        riid == __uuidof(ID3D11Multithread) ||
        riid == __uuidof(ID3D10Multithread) ||
        riid == __uuidof(ID3D11VideoDevice) ||
        riid == __uuidof(ID3D11InfoQueue)   ||
        riid == __uuidof(ID3D11Debug))
    {
        return real_->QueryInterface(riid, ppv);
    }

    // Forward unknown / private driver interfaces (required by NVIDIA DLSS / NGX / NVAPI / OpenVR
    // when unwrapping a proxy ID3D11Device) to the underlying runtime object.
    const HRESULT hr = real_->QueryInterface(riid, ppv);
    if (SUCCEEDED(hr)) {
        vstc::log::LogUnhandledIID("DeviceProxy(fwd)", riid);
    }
    return hr;
}

ULONG STDMETHODCALLTYPE DeviceProxy::AddRef() {
    return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE DeviceProxy::Release() {
    const ULONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0)
        delete this;
    return c;
}

// ── Shared ManagedTexture2D creation ─────────────────────────────

HRESULT DeviceProxy::CreateManagedTexture2D(
    const D3D11_TEXTURE2D_DESC&   desc,
    const D3D11_SUBRESOURCE_DATA* pInitialData,
    Texture2DProxy**              ppProxyOut,
    bool                          is_mip1)
{
    if (is_mip1) {
        if (!pInitialData || !pInitialData[0].pSysMem) {
            return E_INVALIDARG;
        }

        const uint32_t div_shift =
            (std::max(desc.Width, desc.Height) >= 8192u &&
             (desc.Width % 16u) == 0u &&
             (desc.Height % 16u) == 0u)
            ? 2u : 1u;
        const uint32_t low_w = desc.Width >> div_shift;
        const uint32_t low_h = desc.Height >> div_shift;

        std::vector<uint8_t> mip0_compact;
        uint32_t mip0_pitch = 0;
        CompactSubresource(pInitialData[0], desc.Format, desc.Width, desc.Height,
                           mip0_compact, mip0_pitch);

        auto tex = std::make_unique<ManagedTexture>();
        tex->id                 = core_->NextTextureId();
        tex->original_desc      = desc;
        tex->is_downsampled_mip1 = true;
        tex->low_width          = low_w;
        tex->low_height         = low_h;
        tex->state.store(TextureState::Cold_LowMip, std::memory_order_relaxed);

        // Enforce 2048 MB (default) LZ4 system RAM budget BEFORE GPU downsampling,
        // skipping 8K+ sources that exceed max_promote_dim (cannot promote when Cold-locked).
        const uint32_t max_dim = std::max(desc.Width, desc.Height);
        if (max_dim <= core_->Settings().max_promote_dim || core_->Dumper().IsEnabled()) {
            if (!core_->TryCompressAndTrackMip0(
                    tex.get(), mip0_compact.data(),
                    static_cast<uint32_t>(mip0_compact.size()), mip0_pitch, true))
            {
                return E_OUTOFMEMORY;
            }
        }

        std::vector<uint8_t> low_bcn;
        float ds_ms = 0.0f;
        {
            ScopedAtomicCounter ds_guard(&core_->Activity().in_mip1_ds);
            if (!core_->DownsampleColdMip(
                    desc.Format, desc.Width, desc.Height, low_w, low_h, div_shift,
                    mip0_compact.data(), static_cast<uint32_t>(mip0_compact.size()),
                    low_bcn, &ds_ms))
            {
                core_->DiscardTrackedMip0(tex.get());
                return E_FAIL;
            }
        }

        D3D11_TEXTURE2D_DESC low_desc = desc;
        low_desc.Width     = low_w;
        low_desc.Height    = low_h;
        low_desc.MipLevels = 1u;

        D3D11_SUBRESOURCE_DATA low_init{};
        low_init.pSysMem          = low_bcn.data();
        low_init.SysMemPitch      = bcn::RowPitch(desc.Format, low_w);
        low_init.SysMemSlicePitch = static_cast<UINT>(low_bcn.size());

        ID3D11Texture2D* tex_low = nullptr;
        HRESULT hr = E_FAIL;
        {
            ScopedAtomicCounter real_guard(&core_->Activity().in_real_create_tex);
            hr = real_->CreateTexture2D(&low_desc, &low_init, &tex_low);
        }
        if (FAILED(hr) || !tex_low) {
            core_->DiscardTrackedMip0(tex.get());
            return FAILED(hr) ? hr : E_FAIL;
        }

        tex->tex_low = tex_low;
        tex->fingerprint = ComputeMip1TextureFingerprint(
            desc, mip0_compact.data(), static_cast<uint32_t>(mip0_compact.size()));
        tex->mip_written_mask = 1u;

        core_->Stats().managed_initial_data.fetch_add(1, std::memory_order_relaxed);
        core_->RecordDownsampleStats(ds_ms);

        auto* proxy = new Texture2DProxy(tex.get(), this, core_);
        core_->Registry().Register(std::move(tex), proxy, tex_low);
        *ppProxyOut = proxy;
        return S_OK;
    }

    // Build downgraded description: strip Mip 0 -> keep Mip 1..N-1 (for both 2D and Texture2DArray).
    D3D11_TEXTURE2D_DESC low_desc = desc;
    low_desc.Width     = std::max(1u, desc.Width >> 1);
    low_desc.Height    = std::max(1u, desc.Height >> 1);
    low_desc.MipLevels = desc.MipLevels - 1u;

    std::vector<D3D11_SUBRESOURCE_DATA> low_init_vec;
    const D3D11_SUBRESOURCE_DATA* low_init = nullptr;
    if (pInitialData) {
        if (desc.ArraySize <= 1u) {
            low_init = pInitialData + 1;
        } else {
            low_init_vec.resize(static_cast<std::size_t>(desc.ArraySize) * low_desc.MipLevels);
            for (UINT s = 0; s < desc.ArraySize; ++s) {
                for (UINT m = 0; m < low_desc.MipLevels; ++m) {
                    low_init_vec[static_cast<std::size_t>(s) * low_desc.MipLevels + m] =
                        pInitialData[static_cast<std::size_t>(s) * desc.MipLevels + (m + 1u)];
                }
            }
            low_init = low_init_vec.data();
        }
    }

    ID3D11Texture2D* tex_low = nullptr;
    HRESULT hr = E_FAIL;
    {
        ScopedAtomicCounter real_guard(&core_->Activity().in_real_create_tex);
        hr = real_->CreateTexture2D(&low_desc, low_init, &tex_low);
    }
    if (FAILED(hr) || !tex_low) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    const bool is_static_cold = (desc.ArraySize > 1u) || !bcn::IsSupportedBCn(desc.Format);

    auto tex = std::make_unique<ManagedTexture>();
    tex->id             = core_->NextTextureId();
    tex->original_desc  = desc;
    tex->tex_low        = tex_low;
    tex->is_static_cold = is_static_cold;
    tex->state.store(TextureState::Cold_LowMip, std::memory_order_relaxed);

    if (is_static_cold) {
        // Permanent static Mip 0 strip (Texture2DArray / multi-mip RGBA8):
        // zero LZ4 RAM cost and never promoted to Hot_FullMip.
        core_->Stats().managed_initial_data.fetch_add(1, std::memory_order_relaxed);
    } else if (pInitialData && pInitialData[0].pSysMem) {
        core_->Stats().managed_initial_data.fetch_add(1, std::memory_order_relaxed);

        // Compute XXH3_64bits fingerprint directly with RowPitch stripping (normalized format family)
        // BEFORE any Mip 0 copy so .ntcpak hits and >max_promote_dim textures pay zero heap/memcpy cost.
        const void* mip1_ptr = (desc.MipLevels >= 2) ? pInitialData[1].pSysMem : nullptr;
        const uint32_t mip1_pitch = (desc.MipLevels >= 2) ? pInitialData[1].SysMemPitch : 0u;
        const void* mip2_ptr = (desc.MipLevels >= 3) ? pInitialData[2].pSysMem : nullptr;
        const uint32_t mip2_pitch = (desc.MipLevels >= 3) ? pInitialData[2].SysMemPitch : 0u;

        tex->fingerprint = ComputeTextureFingerprintWithPitch(
            desc, mip1_ptr, mip1_pitch, mip2_ptr, mip2_pitch);

        tex->mip_written_mask = (desc.MipLevels >= 32u)
            ? 0xFFFFFFFFu
            : ((1u << desc.MipLevels) - 1u);

        // Check Phase 3 .ntcpak cold archive before allocating/copying Mip 0
        NtcPakLookupResult pak_hit{};
        if (core_->PakArchive().IsMounted() && tex->fingerprint != 0 &&
            core_->PakArchive().Lookup(tex->fingerprint, pak_hit) && pak_hit.entry)
        {
            const auto cid = static_cast<ColdCodecId>(pak_hit.entry->codec_id);
            const bool usable = (cid == ColdCodecId::Lz4RawBCn) ||
                                (cid == ColdCodecId::VstcNeuralLatent && core_->HasNeuralDecoder()) ||
                                (!core_->UseNoDx12() && core_->DX12Backend().IsReady());
            if (usable) {
                tex->has_cold_pak.store(true, std::memory_order_release);
            }
        }

        const bool want_dump =
            core_->Dumper().IsEnabled() && !core_->Dumper().ShouldSkipCapture(tex->fingerprint);
        const uint32_t max_dim = std::max(desc.Width, desc.Height);
        const bool want_lz4 =
            !tex->has_cold_pak.load(std::memory_order_relaxed) &&
            (max_dim <= core_->Settings().max_promote_dim || core_->Dumper().IsEnabled());

        std::vector<uint8_t> mip0_compact;
        uint32_t mip0_pitch = 0;
        if (want_dump || want_lz4) {
            CompactSubresource(pInitialData[0], desc.Format, desc.Width, desc.Height,
                               mip0_compact, mip0_pitch);
        }

        // Non-blocking async DDS dump (Phase 2) if dumping is active & not already dumped
        if (want_dump)
        {
            std::vector<uint8_t> mip1_buf, mip2_buf;
            uint32_t p1 = 0, p2 = 0;
            if (mip1_ptr) {
                CompactSubresource(pInitialData[1], desc.Format,
                                   bcn::MipWidth(desc.Width, 1),
                                   bcn::MipHeight(desc.Height, 1),
                                   mip1_buf, p1);
            }
            if (mip2_ptr) {
                CompactSubresource(pInitialData[2], desc.Format,
                                   bcn::MipWidth(desc.Width, 2),
                                   bcn::MipHeight(desc.Height, 2),
                                   mip2_buf, p2);
            }
            const uint64_t full_bytes = bcn::TotalMipChainSize64(
                desc.Format, desc.Width, desc.Height, desc.MipLevels);
            bool all_mips_ok = (full_bytes > 0);
            std::vector<uint8_t> full_chain;
            full_chain.reserve(static_cast<std::size_t>(full_bytes));
            full_chain.insert(full_chain.end(), mip0_compact.begin(), mip0_compact.end());
            if (!mip1_buf.empty()) full_chain.insert(full_chain.end(), mip1_buf.begin(), mip1_buf.end());
            if (!mip2_buf.empty()) full_chain.insert(full_chain.end(), mip2_buf.begin(), mip2_buf.end());

            for (UINT m = 3; all_mips_ok && m < desc.MipLevels; ++m) {
                if (!pInitialData[m].pSysMem) {
                    all_mips_ok = false;
                    break;
                }
                std::vector<uint8_t> mb;
                uint32_t mp = 0;
                CompactSubresource(pInitialData[m], desc.Format,
                                   bcn::MipWidth(desc.Width, m),
                                   bcn::MipHeight(desc.Height, m),
                                   mb, mp);
                full_chain.insert(full_chain.end(), mb.begin(), mb.end());
            }

            if (all_mips_ok && full_chain.size() >= full_bytes) {
                DumpJob djob{};
                djob.fingerprint    = tex->fingerprint;
                djob.desc           = desc;
                djob.hit_count      = 0;
                djob.full_mip_chain = std::move(full_chain);
                if (core_->Dumper().TryEnqueue(std::move(djob))) {
                    tex->dumped_to_disk.store(true, std::memory_order_release);
                }
            }
        }

        // Phase 1 LZ4 cold cache (active whenever not served by .ntcpak and within promote cap)
        if (want_lz4)
        {
            core_->TryCompressAndTrackMip0(
                tex.get(), mip0_compact.data(),
                static_cast<uint32_t>(mip0_compact.size()), mip0_pitch, false);
        }
    } else {
        core_->Stats().managed_deferred_stream.fetch_add(1, std::memory_order_relaxed);
    }

    auto* proxy = new Texture2DProxy(tex.get(), this, core_);
    core_->Registry().Register(std::move(tex), proxy, tex_low);

    *ppProxyOut = proxy;
    return S_OK;
}

// ── CreateTexture2D ───────────────────────────────────────────────

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateTexture2D(
    const D3D11_TEXTURE2D_DESC*   pDesc,
    const D3D11_SUBRESOURCE_DATA* pInitialData,
    ID3D11Texture2D**             ppTexture2D)
{
    ScopedAtomicCounter tex_guard(core_ ? &core_->Activity().in_create_tex : nullptr);
    const bool has_init = (pInitialData != nullptr && pInitialData[0].pSysMem != nullptr);
    bool is_mip1 = false;
    if (!pDesc || !ppTexture2D || !core_ || !core_->CheckAndRecordManage(*pDesc, has_init, &is_mip1)) {
        ScopedAtomicCounter real_guard(core_ ? &core_->Activity().in_real_create_tex : nullptr);
        return real_->CreateTexture2D(pDesc, pInitialData, ppTexture2D);
    }

    Texture2DProxy* proxy = nullptr;
    const HRESULT hr = CreateManagedTexture2D(*pDesc, pInitialData, &proxy, is_mip1);
    if (FAILED(hr) || !proxy) {
        if (hr != E_OUTOFMEMORY) {
            VSTC_WARN("Device", "CreateTexture2D(tex_low) failed hr=0x%08x - falling back", hr);
        }
        ScopedAtomicCounter real_guard(&core_->Activity().in_real_create_tex);
        return real_->CreateTexture2D(pDesc, pInitialData, ppTexture2D);
    }

    *ppTexture2D = proxy;
    return S_OK;
}

// ── CreateShaderResourceView ──────────────────────────────────────

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateShaderResourceView(
    ID3D11Resource*                        pResource,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* pDesc,
    ID3D11ShaderResourceView**             ppSRView)
{
    ScopedAtomicCounter srv_guard(core_ ? &core_->Activity().in_create_srv : nullptr);
    if (!pResource || !ppSRView || !core_) {
        return real_->CreateShaderResourceView(pResource, pDesc, ppSRView);
    }

    ManagedTexture* tex = nullptr;
    if (FAILED(pResource->QueryInterface(IID_IVSTCManaged, reinterpret_cast<void**>(&tex))) || !tex) {
        return real_->CreateShaderResourceView(pResource, pDesc, ppSRView);
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC low_desc{};
    const D3D11_SHADER_RESOURCE_VIEW_DESC* p_low_desc = nullptr;
    if (pDesc) {
        if (tex->is_downsampled_mip1) {
            p_low_desc = pDesc;
        } else {
            low_desc   = AdjustSRVDescForTexLow(*pDesc, tex->original_desc.MipLevels);
            p_low_desc = &low_desc;
        }
    }

    ID3D11ShaderResourceView* srv_low = nullptr;
    const HRESULT hr = real_->CreateShaderResourceView(tex->tex_low, p_low_desc, &srv_low);
    if (FAILED(hr) || !srv_low)
        return hr;

    auto binding = std::make_unique<SRVBinding>();
    binding->owner   = tex;
    binding->srv_low = srv_low;
    if (pDesc) {
        binding->original_desc = *pDesc;
        binding->has_desc      = true;
    }

    // Hold srv_mutex across the tex_full check and registration so a concurrent
    // UploadSingleUpgrade cannot slip past before this binding is appended.
    core_->AddManagedRef(tex);
    auto* sentinel = new SRVLifetimeSentinel(binding.get(), core_);
    srv_low->SetPrivateDataInterface(IID_VSTCSRV_Sentinel, sentinel);
    sentinel->Release();  // SetPrivateDataInterface holds the active reference

    core_->SrvMap().Insert(srv_low, binding.get());

    {
        std::lock_guard lock(tex->srv_mutex);
        ID3D11ShaderResourceView* initial_active = srv_low;
        if (auto* tf = tex->tex_full.load(std::memory_order_acquire)) {
            ID3D11ShaderResourceView* srv_full = nullptr;
            if (SUCCEEDED(real_->CreateShaderResourceView(tf, pDesc, &srv_full)) && srv_full) {
                binding->srv_full.store(srv_full, std::memory_order_relaxed);
                initial_active = srv_full;
            }
        }
        binding->active_srv.store(initial_active, std::memory_order_release);
        tex->srv_bindings.push_back(std::move(binding));
    }

    *ppSRView = srv_low;
    return S_OK;
}

// ── Context accessors ─────────────────────────────────────────────

void STDMETHODCALLTYPE DeviceProxy::GetImmediateContext(ID3D11DeviceContext** ppImmediateContext) {
    if (!ppImmediateContext) return;

    if (core_) {
        if (auto* existing = core_->GetContextProxy()) {
            existing->AddRef();
            *ppImmediateContext = existing;
            return;
        }
        ID3D11DeviceContext* real_ctx = nullptr;
        real_->GetImmediateContext(&real_ctx);
        if (real_ctx) {
            auto* proxy = new ContextProxy(real_ctx, core_);
            real_ctx->Release();  // ContextProxy::ctor AddRef'd it
            *ppImmediateContext = proxy;
            return;
        }
    }
    real_->GetImmediateContext(ppImmediateContext);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateDeferredContext(
    UINT ContextFlags, ID3D11DeviceContext** ppDeferredContext)
{
    if (!ppDeferredContext)
        return real_->CreateDeferredContext(ContextFlags, nullptr);

    ID3D11DeviceContext* real_def = nullptr;
    const HRESULT hr = real_->CreateDeferredContext(ContextFlags, &real_def);
    if (FAILED(hr) || !real_def)
        return hr;

    auto* proxy = new ContextProxy(real_def, core_);
    real_def->Release();  // ContextProxy::ctor AddRef'd it
    *ppDeferredContext = proxy;
    return S_OK;
}

void STDMETHODCALLTYPE DeviceProxy::GetImmediateContext1(ID3D11DeviceContext1** ppImmediateContext) {
    if (!ppImmediateContext) return;
    ID3D11DeviceContext* ctx = nullptr;
    GetImmediateContext(&ctx);
    *ppImmediateContext = static_cast<ContextProxy*>(ctx);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateDeferredContext1(
    UINT ContextFlags, ID3D11DeviceContext1** ppDeferredContext)
{
    if (!ppDeferredContext)
        return real1_ ? real1_->CreateDeferredContext1(ContextFlags, nullptr) : E_NOINTERFACE;

    ID3D11DeviceContext* ctx = nullptr;
    const HRESULT hr = CreateDeferredContext(ContextFlags, &ctx);
    *ppDeferredContext = SUCCEEDED(hr) ? static_cast<ContextProxy*>(ctx) : nullptr;
    return hr;
}

static ID3D11Resource* UnwrapResourceIfProxy(ID3D11Resource* res) noexcept {
    if (!res) return nullptr;
    ManagedTexture* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(IID_IVSTCManaged, reinterpret_cast<void**>(&tex))) && tex) {
        auto* tf = tex->tex_full.load(std::memory_order_acquire);
        return tf ? tf : tex->tex_low;
    }
    return res;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateUnorderedAccessView(
    ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* d, ID3D11UnorderedAccessView** o)
{
    return real_->CreateUnorderedAccessView(UnwrapResourceIfProxy(r), d, o);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateRenderTargetView(
    ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* d, ID3D11RenderTargetView** o)
{
    return real_->CreateRenderTargetView(UnwrapResourceIfProxy(r), d, o);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateDepthStencilView(
    ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* d, ID3D11DepthStencilView** o)
{
    return real_->CreateDepthStencilView(UnwrapResourceIfProxy(r), d, o);
}

// ── ID3D11Device2 / ID3D11Device3 ─────────────────────────────────

void STDMETHODCALLTYPE DeviceProxy::GetImmediateContext2(ID3D11DeviceContext2** ppImmediateContext) {
    if (!ppImmediateContext) return;
    ID3D11DeviceContext* ctx = nullptr;
    GetImmediateContext(&ctx);
    *ppImmediateContext = static_cast<ContextProxy*>(ctx);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateDeferredContext2(
    UINT ContextFlags, ID3D11DeviceContext2** ppDeferredContext)
{
    if (!ppDeferredContext)
        return real2_ ? real2_->CreateDeferredContext2(ContextFlags, nullptr) : E_NOINTERFACE;
    ID3D11DeviceContext* ctx = nullptr;
    const HRESULT hr = CreateDeferredContext(ContextFlags, &ctx);
    *ppDeferredContext = SUCCEEDED(hr) ? static_cast<ContextProxy*>(ctx) : nullptr;
    return hr;
}

void STDMETHODCALLTYPE DeviceProxy::GetResourceTiling(
    ID3D11Resource* pTiledResource, UINT* pNumTilesForEntireResource,
    D3D11_PACKED_MIP_DESC* pPackedMipDesc, D3D11_TILE_SHAPE* pStandardTileShapeForNonPackedMips,
    UINT* pNumSubresourceTilings, UINT FirstSubresourceTilingToGet,
    D3D11_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips)
{
    if (real2_) {
        real2_->GetResourceTiling(
            UnwrapResourceIfProxy(pTiledResource),
            pNumTilesForEntireResource, pPackedMipDesc,
            pStandardTileShapeForNonPackedMips, pNumSubresourceTilings,
            FirstSubresourceTilingToGet, pSubresourceTilingsForNonPackedMips);
    }
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateTexture2D1(
    const D3D11_TEXTURE2D_DESC1*  pDesc1,
    const D3D11_SUBRESOURCE_DATA* pInitialData,
    ID3D11Texture2D1**            ppTexture2D)
{
    ScopedAtomicCounter tex_guard(core_ ? &core_->Activity().in_create_tex : nullptr);
    if (!real3_) return E_NOINTERFACE;
    if (!pDesc1 || !ppTexture2D || pDesc1->TextureLayout != D3D11_TEXTURE_LAYOUT_UNDEFINED) {
        ScopedAtomicCounter real_guard(core_ ? &core_->Activity().in_real_create_tex : nullptr);
        return real3_->CreateTexture2D1(pDesc1, pInitialData, ppTexture2D);
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width          = pDesc1->Width;
    desc.Height         = pDesc1->Height;
    desc.MipLevels      = pDesc1->MipLevels;
    desc.ArraySize      = pDesc1->ArraySize;
    desc.Format         = pDesc1->Format;
    desc.SampleDesc     = pDesc1->SampleDesc;
    desc.Usage          = pDesc1->Usage;
    desc.BindFlags      = pDesc1->BindFlags;
    desc.CPUAccessFlags = pDesc1->CPUAccessFlags;
    desc.MiscFlags      = pDesc1->MiscFlags;

    const bool has_init = (pInitialData != nullptr && pInitialData[0].pSysMem != nullptr);
    bool is_mip1 = false;
    if (!core_ || !core_->CheckAndRecordManage(desc, has_init, &is_mip1)) {
        ScopedAtomicCounter real_guard(core_ ? &core_->Activity().in_real_create_tex : nullptr);
        return real3_->CreateTexture2D1(pDesc1, pInitialData, ppTexture2D);
    }

    Texture2DProxy* proxy = nullptr;
    const HRESULT hr = CreateManagedTexture2D(desc, pInitialData, &proxy, is_mip1);
    if (FAILED(hr) || !proxy) {
        if (hr != E_OUTOFMEMORY) {
            VSTC_WARN("Device", "CreateTexture2D1(tex_low) failed hr=0x%08x - falling back", hr);
        }
        ScopedAtomicCounter real_guard(core_ ? &core_->Activity().in_real_create_tex : nullptr);
        return real3_->CreateTexture2D1(pDesc1, pInitialData, ppTexture2D);
    }

    *ppTexture2D = proxy;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateShaderResourceView1(
    ID3D11Resource*                         pResource,
    const D3D11_SHADER_RESOURCE_VIEW_DESC1* pDesc1,
    ID3D11ShaderResourceView1**             ppSRView1)
{
    if (!real3_) return E_NOINTERFACE;
    if (!pResource || !ppSRView1 || !core_) {
        return real3_->CreateShaderResourceView1(UnwrapResourceIfProxy(pResource), pDesc1, ppSRView1);
    }

    ManagedTexture* tex = nullptr;
    if (FAILED(pResource->QueryInterface(IID_IVSTCManaged, reinterpret_cast<void**>(&tex))) || !tex) {
        return real3_->CreateShaderResourceView1(pResource, pDesc1, ppSRView1);
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    const D3D11_SHADER_RESOURCE_VIEW_DESC* p_desc = nullptr;
    if (pDesc1) {
        desc.Format        = pDesc1->Format;
        desc.ViewDimension = pDesc1->ViewDimension;
        if (pDesc1->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
            desc.Texture2D.MostDetailedMip = pDesc1->Texture2D.MostDetailedMip;
            desc.Texture2D.MipLevels       = pDesc1->Texture2D.MipLevels;
        } else if (pDesc1->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
            desc.Texture2DArray.MostDetailedMip = pDesc1->Texture2DArray.MostDetailedMip;
            desc.Texture2DArray.MipLevels       = pDesc1->Texture2DArray.MipLevels;
            desc.Texture2DArray.FirstArraySlice = pDesc1->Texture2DArray.FirstArraySlice;
            desc.Texture2DArray.ArraySize       = pDesc1->Texture2DArray.ArraySize;
        }
        p_desc = &desc;
    }

    ID3D11ShaderResourceView* srv = nullptr;
    const HRESULT hr = CreateShaderResourceView(pResource, p_desc, &srv);
    if (FAILED(hr) || !srv)
        return hr;

    const HRESULT qi_hr = srv->QueryInterface(__uuidof(ID3D11ShaderResourceView1),
                                              reinterpret_cast<void**>(ppSRView1));
    srv->Release();
    return qi_hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateUnorderedAccessView1(
    ID3D11Resource* pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* pDesc1, ID3D11UnorderedAccessView1** ppUAView1)
{
    return real3_ ? real3_->CreateUnorderedAccessView1(UnwrapResourceIfProxy(pResource), pDesc1, ppUAView1) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateRenderTargetView1(
    ID3D11Resource* pResource, const D3D11_RENDER_TARGET_VIEW_DESC1* pDesc1, ID3D11RenderTargetView1** ppRTView1)
{
    return real3_ ? real3_->CreateRenderTargetView1(UnwrapResourceIfProxy(pResource), pDesc1, ppRTView1) : E_NOINTERFACE;
}

void STDMETHODCALLTYPE DeviceProxy::GetImmediateContext3(ID3D11DeviceContext3** ppImmediateContext) {
    if (!ppImmediateContext) return;
    ID3D11DeviceContext* ctx = nullptr;
    GetImmediateContext(&ctx);
    *ppImmediateContext = static_cast<ContextProxy*>(ctx);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateDeferredContext3(
    UINT ContextFlags, ID3D11DeviceContext3** ppDeferredContext)
{
    if (!ppDeferredContext)
        return real3_ ? real3_->CreateDeferredContext3(ContextFlags, nullptr) : E_NOINTERFACE;
    ID3D11DeviceContext* ctx = nullptr;
    const HRESULT hr = CreateDeferredContext(ContextFlags, &ctx);
    *ppDeferredContext = SUCCEEDED(hr) ? static_cast<ContextProxy*>(ctx) : nullptr;
    return hr;
}

void STDMETHODCALLTYPE DeviceProxy::WriteToSubresource(
    ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox,
    const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch)
{
    if (real3_) {
        real3_->WriteToSubresource(
            UnwrapResourceIfProxy(pDstResource), DstSubresource, pDstBox,
            pSrcData, SrcRowPitch, SrcDepthPitch);
    }
}

void STDMETHODCALLTYPE DeviceProxy::ReadFromSubresource(
    void* pDstData, UINT DstRowPitch, UINT DstDepthPitch,
    ID3D11Resource* pSrcResource, UINT SrcSubresource, const D3D11_BOX* pSrcBox)
{
    if (real3_) {
        real3_->ReadFromSubresource(
            pDstData, DstRowPitch, DstDepthPitch,
            UnwrapResourceIfProxy(pSrcResource), SrcSubresource, pSrcBox);
    }
}

} // namespace vstc
