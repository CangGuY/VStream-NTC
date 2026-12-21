// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  ID3D11DeviceContext COM proxy implementation
// ═══════════════════════════════════════════════════════════════════
#include "proxy/context_proxy.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include <d3d10.h>
#include <d3d11_4.h>

#include "core/bcn_utils.h"
#include "core/managed_texture.h"
#include "core/vstc_config.h"
#include "core/vstc_core.h"
#include "core/vstc_log.h"
#include "hash/texture_fingerprint.h"
#include "proxy/device_proxy.h"
#include "proxy/texture2d_proxy.h"
#include "streaming/lz4_cache.h"

namespace vstc {

namespace {

ManagedTexture* QueryManaged(ID3D11DeviceChild* res) noexcept {
    if (!res) return nullptr;
    ManagedTexture* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(IID_IVSTCManaged, reinterpret_cast<void**>(&tex))))
        return tex;
    return nullptr;
}

template <typename ChildT>
ChildT* UnwrapDeviceChild(ChildT* child) noexcept {
    if (ManagedTexture* tex = QueryManaged(child)) {
        auto* tf = tex->tex_full.load(std::memory_order_acquire);
        return tf ? tf : tex->tex_low;
    }
    return child;
}

bool IsWriteMapType(D3D11_MAP type) noexcept {
    return type == D3D11_MAP_WRITE ||
           type == D3D11_MAP_WRITE_DISCARD ||
           type == D3D11_MAP_WRITE_NO_OVERWRITE ||
           type == D3D11_MAP_READ_WRITE;
}

// Try to finalize XXH3_64bits fingerprint once Mip 1 (and Mip 2 if present) are ready.
void TryFinalizeFingerprint(ManagedTexture* tex, VSTCCore* core) {
    if (tex->fingerprint != 0) return;

    const bool has_mip1 = (tex->mip_written_mask & (1u << 1)) != 0;
    const bool need_mip2 = (tex->original_desc.MipLevels >= 3);
    const bool has_mip2 = !need_mip2 || ((tex->mip_written_mask & (1u << 2)) != 0);

    if (!has_mip1 || !has_mip2)
        return;

    tex->fingerprint = ComputeTextureFingerprint(
        tex->original_desc,
        tex->mip1_copy.data(), static_cast<uint32_t>(tex->mip1_copy.size()),
        tex->mip2_copy.data(), static_cast<uint32_t>(tex->mip2_copy.size()));

    // Free temporary mip1/mip2 CPU staging copies once hashed
    std::vector<uint8_t>().swap(tex->mip1_copy);
    std::vector<uint8_t>().swap(tex->mip2_copy);

    if (core && tex->fingerprint != 0) {
        core->Registry().UpdateFingerprint(tex, tex->fingerprint);
        NtcPakLookupResult pak_hit{};
        if (core->PakArchive().IsMounted() &&
            core->PakArchive().Lookup(tex->fingerprint, pak_hit) && pak_hit.entry)
        {
            const auto cid = static_cast<ColdCodecId>(pak_hit.entry->codec_id);
            if (cid == ColdCodecId::Lz4RawBCn ||
                (cid == ColdCodecId::VstcNeuralLatent && core->HasNeuralDecoder()) ||
                (!core->UseNoDx12() && core->DX12Backend().IsReady()))
            {
                tex->has_cold_pak.store(true, std::memory_order_release);
            }
        }
    }
}

// Handle a Mip 0 write (full or tiled sub-rect) into tex->mip0_accum and compress via LZ4.
void IngestMip0Write(
    ManagedTexture* tex,
    UINT            dst_x,
    UINT            dst_y,
    uint32_t        region_w,
    uint32_t        region_h,
    const uint8_t*  src_bytes,
    uint32_t        src_pitch,
    uint32_t        src_block_x,
    uint32_t        src_block_y)
{
    const auto& orig = tex->original_desc;
    const uint32_t block_bytes   = bcn::BlockByteSize(orig.Format);
    const uint32_t full_pitch    = bcn::RowPitch(orig.Format, orig.Width);
    const uint32_t full_bytes    = bcn::SliceSize(orig.Format, orig.Width, orig.Height);
    const uint32_t copy_bx       = bcn::BlockCountX(region_w);
    const uint32_t copy_by       = bcn::BlockCountY(region_h);
    const uint32_t copy_row_bytes = copy_bx * block_bytes;

    const bool is_full_mip =
        (dst_x == 0 && dst_y == 0 && region_w == orig.Width && region_h == orig.Height);

    // Fast path: full Mip 0 arrived in one shot and src is already tightly packed
    if (is_full_mip && src_block_x == 0 && src_block_y == 0 && src_pitch == full_pitch) {
        if (LZ4Cache::CompressMip0(*tex, src_bytes, full_bytes, full_pitch)) {
            std::vector<uint8_t>().swap(tex->mip0_accum);
            tex->mip0_tiles_bytes = full_bytes;
            tex->mip_written_mask |= 1u;
            tex->mip0_ready.store(true, std::memory_order_release);
        }
        return;
    }

    // General path: assemble into mip0_accum (supports RowPitch compaction + tiled uploads)
    if (tex->mip0_accum.size() != full_bytes) {
        tex->mip0_accum.assign(full_bytes, 0);
        if (!is_full_mip && tex->mip0_ready.load(std::memory_order_acquire)) {
            LZ4Cache::DecompressMip0(*tex, tex->mip0_accum.data(), full_bytes);
            tex->mip0_tiles_bytes = full_bytes;
        } else {
            tex->mip0_tiles_bytes = 0;
        }
    }

    const uint32_t dst_bx = dst_x / 4u;
    const uint32_t dst_by = dst_y / 4u;

    for (uint32_t r = 0; r < copy_by; ++r) {
        const uint8_t* s_row = src_bytes +
            static_cast<std::size_t>(src_block_y + r) * src_pitch +
            static_cast<std::size_t>(src_block_x) * block_bytes;
        uint8_t* d_row = tex->mip0_accum.data() +
            static_cast<std::size_t>(dst_by + r) * full_pitch +
            static_cast<std::size_t>(dst_bx) * block_bytes;
        std::memcpy(d_row, s_row, copy_row_bytes);
    }

    tex->mip0_tiles_bytes = is_full_mip
        ? full_bytes
        : std::min(full_bytes, tex->mip0_tiles_bytes + copy_row_bytes * copy_by);

    if (tex->mip0_tiles_bytes >= full_bytes) {
        if (LZ4Cache::CompressMip0(*tex, tex->mip0_accum.data(), full_bytes, full_pitch)) {
            std::vector<uint8_t>().swap(tex->mip0_accum);
            tex->mip_written_mask |= 1u;
            tex->mip0_ready.store(true, std::memory_order_release);
        }
    }
}

// If a managed texture is overwritten while Hot_FullMip or Upgrading, invalidate stale full mips.
void InvalidateStaleUpgradeOnWrite(ManagedTexture* tex, VSTCCore* core) {
    const TextureState st = tex->state.load(std::memory_order_acquire);
    if (st == TextureState::Hot_FullMip) {
        const uint64_t frame = core->CurrentFrame();
        {
            std::lock_guard lock(tex->srv_mutex);
            for (auto& b : tex->srv_bindings) {
                b->active_srv.store(b->srv_low, std::memory_order_release);
                if (auto* sf = b->srv_full.exchange(nullptr, std::memory_order_acq_rel))
                    core->Deferred().Enqueue(sf, frame);
            }
        }
        if (auto* tf = tex->tex_full.exchange(nullptr, std::memory_order_acq_rel)) {
            const auto& orig = tex->original_desc;
            const uint64_t full_bytes = bcn::TotalMipChainSize(
                orig.Format, orig.Width, orig.Height, orig.MipLevels);
            core->Deferred().Enqueue(tf, frame, full_bytes);
        }

        tex->state.store(TextureState::Cold_LowMip, std::memory_order_release);
        tex->upgrade_queued.store(false, std::memory_order_release);
    } else if (st == TextureState::Upgrading) {
        TextureState expected = TextureState::Upgrading;
        tex->state.compare_exchange_strong(expected, TextureState::Cold_LowMip,
                                           std::memory_order_acq_rel);
        tex->upgrade_queued.store(false, std::memory_order_release);
    }
}

} // namespace

ContextProxy::ContextProxy(ID3D11DeviceContext* real, VSTCCore* core)
    : real_(real)
    , core_(core)
{
    if (real_) {
        real_->AddRef();
        real_->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&real1_));
        real_->QueryInterface(__uuidof(ID3D11DeviceContext2), reinterpret_cast<void**>(&real2_));
        real_->QueryInterface(__uuidof(ID3D11DeviceContext3), reinterpret_cast<void**>(&real3_));
        real_->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&real4_));
        is_immediate_ = (real_->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE);
    }
    if (core_) {
        if (is_immediate_) {
            core_->SetContextProxy(this);
            core_->OnProxyCreated();
        } else {
            core_->RecordDeferredContext();
        }
    }
}

ContextProxy::~ContextProxy() {
    if (core_ && is_immediate_) {
        if (core_->GetContextProxy() == this)
            core_->SetContextProxy(nullptr);
        core_->OnProxyDestroyed();
    }
    if (real4_) { real4_->Release(); real4_ = nullptr; }
    if (real3_) { real3_->Release(); real3_ = nullptr; }
    if (real2_) { real2_->Release(); real2_ = nullptr; }
    if (real1_) {
        real1_->Release();
        real1_ = nullptr;
    }
    if (real_) {
        real_->Release();
        real_ = nullptr;
    }
}

// ── IUnknown & ID3D11DeviceChild ──────────────────────────────────

HRESULT STDMETHODCALLTYPE ContextProxy::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11DeviceContext))
    {
        AddRef();
        *ppv = static_cast<ID3D11DeviceContext*>(this);
        return S_OK;
    }
    if (riid == __uuidof(ID3D11DeviceContext1)) {
        if (!real1_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        *ppv = static_cast<ID3D11DeviceContext1*>(this);
        return S_OK;
    }
    if (riid == __uuidof(ID3D11DeviceContext2)) {
        if (!real2_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        *ppv = static_cast<ID3D11DeviceContext2*>(this);
        return S_OK;
    }
    if (riid == __uuidof(ID3D11DeviceContext3)) {
        if (!real3_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        *ppv = static_cast<ID3D11DeviceContext3*>(this);
        return S_OK;
    }
    if (riid == __uuidof(ID3D11DeviceContext4)) {
        if (!real4_) { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        *ppv = static_cast<ID3D11DeviceContext4*>(this);
        return S_OK;
    }
    if (riid == __uuidof(ID3D11Multithread)         ||
        riid == __uuidof(ID3D10Multithread)         ||
        riid == __uuidof(ID3DUserDefinedAnnotation) ||
        riid == __uuidof(ID3D11VideoContext))
    {
        return real_->QueryInterface(riid, ppv);
    }

    // Forward private driver interfaces (NVIDIA DLSS / NGX / NVAPI / OpenVR) to real context.
    const HRESULT hr = real_->QueryInterface(riid, ppv);
    if (SUCCEEDED(hr)) {
        vstc::log::LogUnhandledIID("ContextProxy(fwd)", riid);
    }
    return hr;
}

ULONG STDMETHODCALLTYPE ContextProxy::AddRef() {
    return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE ContextProxy::Release() {
    const ULONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0)
        delete this;
    return c;
}

void STDMETHODCALLTYPE ContextProxy::GetDevice(ID3D11Device** ppDevice) {
    if (!ppDevice) return;
    if (core_) {
        if (auto* dev = core_->GetDeviceProxy()) {
            dev->AddRef();
            *ppDevice = dev;
            return;
        }
    }
    real_->GetDevice(ppDevice);
}

// ── Hot Path: *SetShaderResources ─────────────────────────────────

void ContextProxy::SetShaderResourcesImpl(
    SetSRVFn                         real_fn,
    UINT                             StartSlot,
    UINT                             NumViews,
    ID3D11ShaderResourceView* const* ppSRVs)
{
    if (!ppSRVs || NumViews == 0 || !core_) {
        (real_->*real_fn)(StartSlot, NumViews, ppSRVs);
        return;
    }

    ID3D11ShaderResourceView* unwrapped[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
    const UINT count = std::min<UINT>(NumViews, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
    const uint64_t frame = core_->CurrentFrame();
    SRVMap& srv_map = core_->SrvMap();

    bool any_managed = false;
    DeferredBindGuard deferred_guard(core_, !is_immediate_);

    for (UINT i = 0; i < count; ++i) {
        ID3D11ShaderResourceView* view = ppSRVs[i];
        unwrapped[i] = view;

        if (SRVBinding* b = srv_map.Lookup(view)) {
            any_managed = true;
            ManagedTexture* tex = b->owner;
            tex->last_used_frame.store(frame, std::memory_order_relaxed);
            tex->hit_count.fetch_add(1, std::memory_order_relaxed);
            unwrapped[i] = b->active_srv.load(std::memory_order_acquire);

            if (core_->CanEnqueueTexture(tex, frame))
            {
                if (is_immediate_) {
                    core_->TryEnqueueUpgrade(tex, frame);
                } else {
                    core_->RecordDeferredSrvHit();
                    if (!tex->want_upgrade.load(std::memory_order_relaxed)) {
                        tex->want_upgrade.store(true, std::memory_order_release);
                        core_->MarkDeferredUpgradeHint();
                    }
                }
            }
        }
    }

    (real_->*real_fn)(StartSlot, count, any_managed ? unwrapped : ppSRVs);
}

void STDMETHODCALLTYPE ContextProxy::PSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) {
    SetShaderResourcesImpl(&ID3D11DeviceContext::PSSetShaderResources, s, n, pp);
}
void STDMETHODCALLTYPE ContextProxy::VSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) {
    SetShaderResourcesImpl(&ID3D11DeviceContext::VSSetShaderResources, s, n, pp);
}
void STDMETHODCALLTYPE ContextProxy::GSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) {
    SetShaderResourcesImpl(&ID3D11DeviceContext::GSSetShaderResources, s, n, pp);
}
void STDMETHODCALLTYPE ContextProxy::HSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) {
    SetShaderResourcesImpl(&ID3D11DeviceContext::HSSetShaderResources, s, n, pp);
}
void STDMETHODCALLTYPE ContextProxy::DSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) {
    SetShaderResourcesImpl(&ID3D11DeviceContext::DSSetShaderResources, s, n, pp);
}
void STDMETHODCALLTYPE ContextProxy::CSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) {
    SetShaderResourcesImpl(&ID3D11DeviceContext::CSSetShaderResources, s, n, pp);
}

// ── Map / Unmap (Staging Shadow Capture) ──────────────────────────

HRESULT STDMETHODCALLTYPE ContextProxy::Map(
    ID3D11Resource*           r,
    UINT                      sub,
    D3D11_MAP                 type,
    UINT                      flags,
    D3D11_MAPPED_SUBRESOURCE* mapped)
{
    // Managed textures are USAGE_DEFAULT/IMMUTABLE wrappers; never pass a wrapper pointer to real_->Map().
    if (QueryManaged(r)) {
        return E_INVALIDARG;
    }
    const HRESULT hr = real_->Map(r, sub, type, flags, mapped);
    if (SUCCEEDED(hr) && mapped && mapped->pData && core_ && IsWriteMapType(type)) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC desc{};
            static_cast<ID3D11Texture2D*>(r)->GetDesc(&desc);
            if ((desc.Usage == D3D11_USAGE_STAGING || desc.Usage == D3D11_USAGE_DYNAMIC) &&
                bcn::IsSupportedBCn(desc.Format) &&
                desc.Width >= 256u)
            {
                core_->Shadow().OnMapWrite(r, sub, *mapped, desc);
            }
        }
    }
    return hr;
}

void STDMETHODCALLTYPE ContextProxy::Unmap(ID3D11Resource* r, UINT sub) {
    if (QueryManaged(r)) return;
    if (core_ && r) {
        core_->Shadow().OnPreUnmap(r, sub, core_->CurrentFrame());
    }
    real_->Unmap(r, sub);
}

// ── UpdateSubresource ─────────────────────────────────────────────

void STDMETHODCALLTYPE ContextProxy::UpdateSubresource(
    ID3D11Resource*  dst,
    UINT             sub,
    const D3D11_BOX* box,
    const void*      data,
    UINT             row,
    UINT             depth)
{
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    UpdateSubresourceImpl(dst, sub, box, data, row, depth);
}

void ContextProxy::UpdateSubresourceImpl(
    ID3D11Resource*  dst,
    UINT             sub,
    const D3D11_BOX* box,
    const void*      data,
    UINT             row,
    UINT             depth)
{
    ManagedTexture* tex = QueryManaged(dst);
    if (!tex || !core_ || !data) {
        real_->UpdateSubresource(dst, sub, box, data, row, depth);
        return;
    }

    const UINT orig_mips = std::max<UINT>(1u, tex->original_desc.MipLevels);
    const UINT arr_size  = std::max<UINT>(1u, tex->original_desc.ArraySize);
    const UINT slice     = sub / orig_mips;
    const UINT mip       = sub % orig_mips;
    if (slice >= arr_size || mip >= orig_mips)
        return;

    if (tex->is_static_cold) {
        if (mip == 0u || orig_mips <= 1u) return;
        const UINT low_sub = slice * (orig_mips - 1u) + (mip - 1u);
        real_->UpdateSubresource(tex->tex_low, low_sub, box, data, row, depth);
        return;
    }

    InvalidateStaleUpgradeOnWrite(tex, core_);

    const uint32_t mip_w = bcn::MipWidth(tex->original_desc.Width, mip);
    const uint32_t mip_h = bcn::MipHeight(tex->original_desc.Height, mip);
    const uint32_t dx = box ? box->left : 0u;
    const uint32_t dy = box ? box->top  : 0u;
    const uint32_t rw = box ? (box->right  - box->left) : mip_w;
    const uint32_t rh = box ? (box->bottom - box->top)  : mip_h;
    const uint32_t pitch = (row > 0) ? row : bcn::RowPitch(tex->original_desc.Format, rw);

    if (mip == 0) {
        std::lock_guard stream_lock(tex->stream_mutex);
        IngestMip0Write(tex, dx, dy, rw, rh, static_cast<const uint8_t*>(data), pitch, 0, 0);
        return;  // Drop GPU upload for Mip 0 (stored in LZ4 RAM)
    }

    // Mip 1 or Mip 2: capture for deferred XXH3 fingerprint if full mip update
    if ((mip == 1 || mip == 2) && tex->fingerprint == 0 && dx == 0 && dy == 0 && rw == mip_w && rh == mip_h) {
        std::lock_guard stream_lock(tex->stream_mutex);
        const uint32_t compact_pitch = bcn::RowPitch(tex->original_desc.Format, mip_w);
        const uint32_t rows          = bcn::BlockCountY(mip_h);
        auto& target_buf = (mip == 1) ? tex->mip1_copy : tex->mip2_copy;
        target_buf.resize(static_cast<std::size_t>(compact_pitch) * rows);
        const auto* src_bytes = static_cast<const uint8_t*>(data);
        for (uint32_t r = 0; r < rows; ++r) {
            std::memcpy(target_buf.data() + static_cast<std::size_t>(r) * compact_pitch,
                        src_bytes         + static_cast<std::size_t>(r) * pitch,
                        compact_pitch);
        }
        tex->mip_written_mask |= (1u << mip);
        TryFinalizeFingerprint(tex, core_);
    }

    real_->UpdateSubresource(tex->tex_low, mip - 1u, box, data, row, depth);
}

// ── CopySubresourceRegion ─────────────────────────────────────────

void STDMETHODCALLTYPE ContextProxy::CopySubresourceRegion(
    ID3D11Resource*  dst, UINT dsub, UINT dx, UINT dy, UINT dz,
    ID3D11Resource*  src, UINT ssub, const D3D11_BOX* box)
{
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    CopySubresourceRegionImpl(dst, dsub, dx, dy, dz, src, ssub, box);
}

void ContextProxy::CopySubresourceRegionImpl(
    ID3D11Resource*  dst, UINT dsub, UINT dx, UINT dy, UINT dz,
    ID3D11Resource*  src, UINT ssub, const D3D11_BOX* box)
{
    ManagedTexture* dst_tex = QueryManaged(dst);
    ManagedTexture* src_tex = QueryManaged(src);

    // Neither side is managed → pure passthrough
    if (!dst_tex && !src_tex) {
        real_->CopySubresourceRegion(dst, dsub, dx, dy, dz, src, ssub, box);
        return;
    }

    // Source is managed (uncommon clone/readback): remap ssub (slice*mips + mip) → tex_low or tex_full
    if (!dst_tex && src_tex) {
        if (auto* tf = src_tex->tex_full.load(std::memory_order_acquire)) {
            real_->CopySubresourceRegion(dst, dsub, dx, dy, dz, tf, ssub, box);
        } else if (!src_tex->is_downsampled_mip1) {
            const UINT orig_mips = std::max<UINT>(1u, src_tex->original_desc.MipLevels);
            const UINT slice     = ssub / orig_mips;
            const UINT mip       = ssub % orig_mips;
            if (mip >= 1u && orig_mips > 1u) {
                const UINT low_sub = slice * (orig_mips - 1u) + (mip - 1u);
                real_->CopySubresourceRegion(dst, dsub, dx, dy, dz, src_tex->tex_low, low_sub, box);
            } else {
                VSTC_WARN("Context", "CopySubresourceRegion from Cold Mip 0 (tex id=%u) skipped", src_tex->id);
            }
        } else {
            VSTC_WARN("Context", "CopySubresourceRegion from Cold Mip 0 (tex id=%u) skipped", src_tex->id);
        }
        return;
    }

    // Destination is managed
    const UINT dst_mips = std::max<UINT>(1u, dst_tex->original_desc.MipLevels);
    const UINT dst_arr  = std::max<UINT>(1u, dst_tex->original_desc.ArraySize);
    const UINT dst_slice = dsub / dst_mips;
    const UINT mip       = dsub % dst_mips;
    if (dst_slice >= dst_arr || mip >= dst_mips)
        return;

    if (dst_tex->is_static_cold) {
        if (mip == 0u || dst_mips <= 1u) return;
        ID3D11Resource* real_src = src;
        UINT            real_ssub = ssub;
        if (src_tex) {
            if (auto* tf = src_tex->tex_full.load(std::memory_order_acquire)) {
                real_src = tf;
            } else if (!src_tex->is_downsampled_mip1) {
                const UINT smips = std::max<UINT>(1u, src_tex->original_desc.MipLevels);
                const UINT sslice = ssub / smips;
                const UINT smip   = ssub % smips;
                if (smip >= 1u && smips > 1u) {
                    real_src  = src_tex->tex_low;
                    real_ssub = sslice * (smips - 1u) + (smip - 1u);
                } else {
                    return;
                }
            } else {
                return;
            }
        }
        const UINT low_dsub = dst_slice * (dst_mips - 1u) + (mip - 1u);
        real_->CopySubresourceRegion(dst_tex->tex_low, low_dsub, dx, dy, dz, real_src, real_ssub, box);
        return;
    }

    InvalidateStaleUpgradeOnWrite(dst_tex, core_);

    const uint32_t mip_w = bcn::MipWidth(dst_tex->original_desc.Width, mip);
    const uint32_t mip_h = bcn::MipHeight(dst_tex->original_desc.Height, mip);
    const uint32_t src_bx = box ? (box->left / 4u) : 0u;
    const uint32_t src_by = box ? (box->top  / 4u) : 0u;
    const uint32_t rw     = box ? (box->right  - box->left) : mip_w;
    const uint32_t rh     = box ? (box->bottom - box->top)  : mip_h;

    if (mip == 0) {
        // Prefer CPU staging shadow captured in Map/Unmap (zero GPU readback)
        StagingShadowEntry shadow;
        if (core_->Shadow().TryCopyShadow(src, ssub, shadow)) {
            std::lock_guard stream_lock(dst_tex->stream_mutex);
            IngestMip0Write(
                dst_tex, dx, dy, rw, rh,
                shadow.compact_data.data(), shadow.compact_pitch,
                src_bx, src_by);
            return;
        }

        if (!is_immediate_) {
            VSTC_WARN("Context", "Deferred CopySubresourceRegion Mip 0 without staging shadow (tex id=%u) skipped",
                      dst_tex->id);
            return;
        }

        // Fallback: source was GPU-only DEFAULT/IMMUTABLE (never Map'd) → internal readback
        ID3D11Resource* real_src = src;
        UINT            real_ssub = ssub;
        if (src_tex) {
            real_src = src_tex->tex_full.load(std::memory_order_acquire);
            if (!real_src) {
                VSTC_WARN("Context", "CopySubresourceRegion Mip 0 from cold managed tex skipped");
                return;
            }
        }

        std::vector<uint8_t> readback_buf;
        uint32_t readback_pitch = 0;
        if (core_->Shadow().ReadbackFallback(
                core_->RealDevice(), real_, real_src, real_ssub, box,
                dst_tex->original_desc.Format, rw, rh,
                readback_buf, readback_pitch))
        {
            std::lock_guard stream_lock(dst_tex->stream_mutex);
            IngestMip0Write(
                dst_tex, dx, dy, rw, rh,
                readback_buf.data(), readback_pitch, 0, 0);
        }
        return;
    }

    // Mip 1..N-1: record Mip 1/2 fingerprint bytes if available in shadow
    if ((mip == 1 || mip == 2) && dst_tex->fingerprint == 0 &&
        dx == 0 && dy == 0 && rw == mip_w && rh == mip_h)
    {
        StagingShadowEntry shadow;
        if (core_->Shadow().TryCopyShadow(src, ssub, shadow)) {
            std::lock_guard stream_lock(dst_tex->stream_mutex);
            const uint32_t compact_pitch = bcn::RowPitch(dst_tex->original_desc.Format, mip_w);
            const uint32_t rows          = bcn::BlockCountY(mip_h);
            const uint32_t block_bytes   = bcn::BlockByteSize(dst_tex->original_desc.Format);
            auto& target_buf = (mip == 1) ? dst_tex->mip1_copy : dst_tex->mip2_copy;
            target_buf.resize(static_cast<std::size_t>(compact_pitch) * rows);
            for (uint32_t r = 0; r < rows; ++r) {
                std::memcpy(
                    target_buf.data() + static_cast<std::size_t>(r) * compact_pitch,
                    shadow.compact_data.data() +
                        static_cast<std::size_t>(src_by + r) * shadow.compact_pitch +
                        static_cast<std::size_t>(src_bx) * block_bytes,
                    compact_pitch);
            }
            dst_tex->mip_written_mask |= (1u << mip);
            TryFinalizeFingerprint(dst_tex, core_);
        }
    }

    ID3D11Resource* real_src = src;
    UINT            real_ssub = ssub;
    if (src_tex) {
        if (auto* tf = src_tex->tex_full.load(std::memory_order_acquire)) {
            real_src = tf;
        } else if (!src_tex->is_downsampled_mip1 && ssub >= 1u) {
            real_src  = src_tex->tex_low;
            real_ssub = ssub - 1u;
        } else {
            VSTC_WARN("Context", "CopySubresourceRegion from Cold Mip 0 into managed tex skipped");
            return;
        }
    }

    real_->CopySubresourceRegion(dst_tex->tex_low, mip - 1u, dx, dy, dz, real_src, real_ssub, box);
}

// ── CopyResource ──────────────────────────────────────────────────

void STDMETHODCALLTYPE ContextProxy::CopyResource(ID3D11Resource* dst, ID3D11Resource* src) {
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    ManagedTexture* dst_tex = QueryManaged(dst);
    ManagedTexture* src_tex = QueryManaged(src);
    if (!dst_tex && !src_tex) {
        real_->CopyResource(dst, src);
        return;
    }

    const UINT mips = dst_tex
        ? dst_tex->original_desc.MipLevels
        : src_tex->original_desc.MipLevels;
    const UINT arr = std::max<UINT>(1u, dst_tex
        ? dst_tex->original_desc.ArraySize
        : src_tex->original_desc.ArraySize);

    for (UINT s = 0; s < arr; ++s) {
        for (UINT m = 0; m < mips; ++m) {
            const UINT sub = s * mips + m;
            CopySubresourceRegionImpl(dst, sub, 0, 0, 0, src, sub, nullptr);
        }
    }
}

void STDMETHODCALLTYPE ContextProxy::OMSetRenderTargets(
    UINT n, ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* ds)
{
    real_->OMSetRenderTargets(n, rt, ds);
    if (is_immediate_ && core_ && ((++vr_om_counter_ & 63u) == 0u)) {
        core_->MaybeTickVrFrame();
    }
}

void STDMETHODCALLTYPE ContextProxy::Flush() {
    real_->Flush();
    if (is_immediate_ && core_) {
        core_->MaybeTickVrFrame();
    }
}

void STDMETHODCALLTYPE ContextProxy::Flush1(D3D11_CONTEXT_TYPE ContextType, HANDLE hEvent) {
    if (real3_) {
        real3_->Flush1(ContextType, hEvent);
    }
    if (is_immediate_ && core_) {
        core_->MaybeTickVrFrame();
    }
}

void STDMETHODCALLTYPE ContextProxy::ExecuteCommandList(ID3D11CommandList* cl, BOOL rs) {
    vstc::log::SetLastStage("Ctx::ExecuteCommandList", core_ ? core_->CurrentFrame() : 0);
    {
        DeferredBindGuard deferred_guard(core_, core_ != nullptr);
        real_->ExecuteCommandList(cl, rs);
    }
    if (is_immediate_ && core_) {
        core_->MaybeTickVrFrame();
    }
}

HRESULT STDMETHODCALLTYPE ContextProxy::FinishCommandList(BOOL rd, ID3D11CommandList** cl) {
    vstc::log::SetLastStage("Ctx::FinishCommandList", core_ ? core_->CurrentFrame() : 0);
    DeferredBindGuard deferred_guard(core_, core_ != nullptr);
    return real_->FinishCommandList(rd, cl);
}

void STDMETHODCALLTYPE ContextProxy::ClearState() {
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    real_->ClearState();
}

// ── Unwrapping & ID3D11DeviceContext1 ─────────────────────────────

void STDMETHODCALLTYPE ContextProxy::SetResourceMinLOD(ID3D11Resource* r, FLOAT lod) {
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    if (ManagedTexture* tex = QueryManaged(r)) {
        if ((tex->original_desc.MiscFlags & D3D11_RESOURCE_MISC_RESOURCE_CLAMP) == 0) {
            return;
        }
        tex->min_lod.store(lod, std::memory_order_relaxed);
        if (tex->tex_low) {
            const float low_lod = tex->is_downsampled_mip1 ? lod : std::max(0.0f, lod - 1.0f);
            real_->SetResourceMinLOD(tex->tex_low, low_lod);
        }
        if (auto* tf = tex->tex_full.load(std::memory_order_acquire))
            real_->SetResourceMinLOD(tf, lod);
        return;
    }
    real_->SetResourceMinLOD(r, lod);
}

FLOAT STDMETHODCALLTYPE ContextProxy::GetResourceMinLOD(ID3D11Resource* r) {
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    if (ManagedTexture* tex = QueryManaged(r)) {
        if ((tex->original_desc.MiscFlags & D3D11_RESOURCE_MISC_RESOURCE_CLAMP) == 0) {
            return tex->min_lod.load(std::memory_order_relaxed);
        }
        if (auto* tf = tex->tex_full.load(std::memory_order_acquire))
            return real_->GetResourceMinLOD(tf);
        if (tex->tex_low) {
            const float v = real_->GetResourceMinLOD(tex->tex_low);
            return tex->is_downsampled_mip1 ? v : (v + 1.0f);
        }
        return 0.0f;
    }
    return real_->GetResourceMinLOD(r);
}

void STDMETHODCALLTYPE ContextProxy::ResolveSubresource(
    ID3D11Resource* d, UINT ds, ID3D11Resource* s, UINT ss, DXGI_FORMAT f)
{
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    auto unwrap = [](ID3D11Resource* res, UINT& sub) -> ID3D11Resource* {
        if (ManagedTexture* tex = QueryManaged(res)) {
            if (auto* tf = tex->tex_full.load(std::memory_order_acquire))
                return tf;
            if (!tex->is_downsampled_mip1) {
                sub = (sub > 0) ? (sub - 1u) : 0u;
            }
            return tex->tex_low;
        }
        return res;
    };
    real_->ResolveSubresource(unwrap(d, ds), ds, unwrap(s, ss), ss, f);
}

void STDMETHODCALLTYPE ContextProxy::CopySubresourceRegion1(
    ID3D11Resource* pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ,
    ID3D11Resource* pSrcResource, UINT SrcSubresource, const D3D11_BOX* pSrcBox,
    UINT CopyFlags)
{
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    if (QueryManaged(pDstResource) || QueryManaged(pSrcResource)) {
        CopySubresourceRegionImpl(
            pDstResource, DstSubresource, DstX, DstY, DstZ,
            pSrcResource, SrcSubresource, pSrcBox);
        return;
    }
    if (real1_) {
        real1_->CopySubresourceRegion1(
            pDstResource, DstSubresource, DstX, DstY, DstZ,
            pSrcResource, SrcSubresource, pSrcBox, CopyFlags);
    } else {
        real_->CopySubresourceRegion(
            pDstResource, DstSubresource, DstX, DstY, DstZ,
            pSrcResource, SrcSubresource, pSrcBox);
    }
}

void STDMETHODCALLTYPE ContextProxy::UpdateSubresource1(
    ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox,
    const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch,
    UINT CopyFlags)
{
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    if (QueryManaged(pDstResource)) {
        UpdateSubresourceImpl(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
        return;
    }
    if (real1_) {
        real1_->UpdateSubresource1(
            pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch, CopyFlags);
    } else {
        real_->UpdateSubresource(
            pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
    }
}

void STDMETHODCALLTYPE ContextProxy::DiscardResource(ID3D11Resource* pResource) {
    if (!real1_) return;
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    if (ManagedTexture* tex = QueryManaged(pResource)) {
        if (auto* tf = tex->tex_full.load(std::memory_order_acquire))
            real1_->DiscardResource(tf);
        if (tex->tex_low)
            real1_->DiscardResource(tex->tex_low);
        return;
    }
    real1_->DiscardResource(pResource);
}

// ── ID3D11DeviceContext2 ──────────────────────────────────────────

HRESULT STDMETHODCALLTYPE ContextProxy::UpdateTileMappings(
    ID3D11Resource*                        pTiledResource,
    UINT                                   NumTiledResourceRegions,
    const D3D11_TILED_RESOURCE_COORDINATE* pTiledResourceRegionStartCoordinates,
    const D3D11_TILE_REGION_SIZE*          pTiledResourceRegionSizes,
    ID3D11Buffer*                          pTilePool,
    UINT                                   NumRanges,
    const UINT*                            pRangeFlags,
    const UINT*                            pTilePoolStartOffsets,
    const UINT*                            pRangeTileCounts,
    UINT                                   Flags)
{
    if (!real2_) return E_NOINTERFACE;
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    return real2_->UpdateTileMappings(
        UnwrapDeviceChild(pTiledResource), NumTiledResourceRegions,
        pTiledResourceRegionStartCoordinates, pTiledResourceRegionSizes,
        pTilePool, NumRanges, pRangeFlags, pTilePoolStartOffsets, pRangeTileCounts, Flags);
}

HRESULT STDMETHODCALLTYPE ContextProxy::CopyTileMappings(
    ID3D11Resource*                        pDestTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE* pDestRegionStartCoordinate,
    ID3D11Resource*                        pSourceTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE* pSourceRegionStartCoordinate,
    const D3D11_TILE_REGION_SIZE*          pTileRegionSize,
    UINT                                   Flags)
{
    if (!real2_) return E_NOINTERFACE;
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    return real2_->CopyTileMappings(
        UnwrapDeviceChild(pDestTiledResource), pDestRegionStartCoordinate,
        UnwrapDeviceChild(pSourceTiledResource), pSourceRegionStartCoordinate,
        pTileRegionSize, Flags);
}

void STDMETHODCALLTYPE ContextProxy::CopyTiles(
    ID3D11Resource*                        pTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE* pTileRegionStartCoordinate,
    const D3D11_TILE_REGION_SIZE*          pTileRegionSize,
    ID3D11Buffer*                          pBuffer,
    UINT64                                 BufferStartOffsetInBytes,
    UINT                                   Flags)
{
    if (!real2_) return;
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    real2_->CopyTiles(
        UnwrapDeviceChild(pTiledResource), pTileRegionStartCoordinate, pTileRegionSize,
        pBuffer, BufferStartOffsetInBytes, Flags);
}

void STDMETHODCALLTYPE ContextProxy::UpdateTiles(
    ID3D11Resource*                        pDestTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE* pDestTileRegionStartCoordinate,
    const D3D11_TILE_REGION_SIZE*          pDestTileRegionSize,
    const void*                            pSourceTileData,
    UINT                                   Flags)
{
    if (!real2_) return;
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    real2_->UpdateTiles(
        UnwrapDeviceChild(pDestTiledResource), pDestTileRegionStartCoordinate, pDestTileRegionSize,
        pSourceTileData, Flags);
}

void STDMETHODCALLTYPE ContextProxy::TiledResourceBarrier(
    ID3D11DeviceChild* pTiledResourceOrViewAccessBeforeBarrier,
    ID3D11DeviceChild* pTiledResourceOrViewAccessAfterBarrier)
{
    if (!real2_) return;
    DeferredBindGuard deferred_guard(core_, !is_immediate_);
    real2_->TiledResourceBarrier(
        UnwrapDeviceChild(pTiledResourceOrViewAccessBeforeBarrier),
        UnwrapDeviceChild(pTiledResourceOrViewAccessAfterBarrier));
}

} // namespace vstc
