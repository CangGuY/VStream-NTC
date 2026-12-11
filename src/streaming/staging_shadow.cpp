// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Staging shadow capture & GPU readback fallback
// ═══════════════════════════════════════════════════════════════════
#include "streaming/staging_shadow.h"

#include <algorithm>
#include <cstring>
#include <smmintrin.h>   // SSE4.1 _mm_stream_load_si128 (MOVNTDQA) for WC staging pages

#include "core/bcn_utils.h"
#include "core/vstc_log.h"

namespace vstc {

namespace {

// Copy `bytes` from possibly Write-Combined mapped memory using streaming loads
// when src is 16-byte aligned, falling back to memcpy for unaligned tails.
void FastCopyFromMapped(uint8_t* dst, const uint8_t* src, uint32_t bytes) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(src);
    if ((addr & 15u) == 0 && bytes >= 16u) {
        const uint32_t vec_bytes = bytes & ~15u;
        for (uint32_t off = 0; off < vec_bytes; off += 16u) {
            const __m128i v = _mm_stream_load_si128(
                reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + off)));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off), v);
        }
        if (vec_bytes < bytes)
            std::memcpy(dst + vec_bytes, src + vec_bytes, bytes - vec_bytes);
        return;
    }
    std::memcpy(dst, src, bytes);
}

void CompactBCnSurface(
    const uint8_t* src,
    uint32_t       src_pitch,
    DXGI_FORMAT    fmt,
    uint32_t       width,
    uint32_t       height,
    std::vector<uint8_t>& out_compact,
    uint32_t&             out_pitch)
{
    const uint32_t compact_pitch = bcn::RowPitch(fmt, width);
    const uint32_t block_rows    = bcn::BlockCountY(height);
    out_pitch = compact_pitch;
    out_compact.resize(static_cast<std::size_t>(compact_pitch) * block_rows);

    for (uint32_t r = 0; r < block_rows; ++r) {
        FastCopyFromMapped(
            out_compact.data() + static_cast<std::size_t>(r) * compact_pitch,
            src                + static_cast<std::size_t>(r) * src_pitch,
            compact_pitch);
    }
}

} // namespace

void StagingShadowTracker::OnMapWrite(
    ID3D11Resource*                 res,
    UINT                            subresource,
    const D3D11_MAPPED_SUBRESOURCE& mapped,
    const D3D11_TEXTURE2D_DESC&     desc)
{
    if (!res || !mapped.pData) return;

    // Derive mip dimensions if subresource is within a mipmapped staging texture
    const UINT mip = (desc.MipLevels > 0) ? (subresource % desc.MipLevels) : 0;
    const uint32_t w = bcn::MipWidth(desc.Width, mip);
    const uint32_t h = bcn::MipHeight(desc.Height, mip);

    std::lock_guard lock(mutex_);
    active_maps_[SubresourceKey{res, subresource}] = ActiveMapping{
        mapped.pData,
        mapped.RowPitch,
        w,
        h,
        desc.Format
    };
}

void StagingShadowTracker::OnPreUnmap(
    ID3D11Resource* res, UINT subresource, uint64_t current_frame)
{
    ActiveMapping active{};
    {
        std::lock_guard lock(mutex_);
        auto it = active_maps_.find(SubresourceKey{res, subresource});
        if (it == active_maps_.end()) return;
        active = it->second;
        active_maps_.erase(it);
    }

    StagingShadowEntry entry{};
    CompactBCnSurface(
        static_cast<const uint8_t*>(active.mapped_ptr),
        active.row_pitch,
        active.format,
        active.width,
        active.height,
        entry.compact_data,
        entry.compact_pitch);

    entry.width         = active.width;
    entry.height        = active.height;
    entry.format        = active.format;
    entry.frame_written = current_frame;

    std::lock_guard lock(mutex_);
    shadows_[SubresourceKey{res, subresource}] = std::move(entry);
}

bool StagingShadowTracker::TryCopyShadow(
    ID3D11Resource* res, UINT subresource, StagingShadowEntry& out) const
{
    std::lock_guard lock(mutex_);
    auto it = shadows_.find(SubresourceKey{res, subresource});
    if (it == shadows_.end()) return false;
    out = it->second;
    return true;
}

void StagingShadowTracker::RemoveResource(ID3D11Resource* res) {
    if (!res) return;
    std::lock_guard lock(mutex_);
    for (auto it = active_maps_.begin(); it != active_maps_.end(); ) {
        it = (it->first.resource == res) ? active_maps_.erase(it) : std::next(it);
    }
    for (auto it = shadows_.begin(); it != shadows_.end(); ) {
        it = (it->first.resource == res) ? shadows_.erase(it) : std::next(it);
    }
}

void StagingShadowTracker::PruneOlderThan(uint64_t min_frame) {
    std::lock_guard lock(mutex_);
    for (auto it = shadows_.begin(); it != shadows_.end(); ) {
        it = (it->second.frame_written < min_frame) ? shadows_.erase(it) : std::next(it);
    }
}

bool StagingShadowTracker::ReadbackFallback(
    ID3D11Device*         real_device,
    ID3D11DeviceContext*  real_ctx,
    ID3D11Resource*       src,
    UINT                  src_sub,
    const D3D11_BOX*      src_box,
    DXGI_FORMAT           fmt,
    uint32_t              width,
    uint32_t              height,
    std::vector<uint8_t>& out_compact,
    uint32_t&             out_pitch)
{
    if (!real_device || !real_ctx || !src) return false;

    const DXGI_FORMAT typeless = bcn::ToTypeless(fmt);
    if (typeless == DXGI_FORMAT_UNKNOWN) return false;

    std::lock_guard lock(mutex_);

    const bool need_recreate =
        !readback_tex_ ||
        readback_fmt_ != typeless ||
        readback_width_ < width ||
        readback_height_ < height;

    if (need_recreate) {
        if (readback_tex_) {
            readback_tex_->Release();
            readback_tex_ = nullptr;
        }
        const uint32_t alloc_w = std::max(readback_width_,  width);
        const uint32_t alloc_h = std::max(readback_height_, height);

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width            = alloc_w;
        desc.Height           = alloc_h;
        desc.MipLevels        = 1;
        desc.ArraySize        = 1;
        desc.Format           = typeless;
        desc.SampleDesc.Count = 1;
        desc.Usage            = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;

        if (FAILED(real_device->CreateTexture2D(&desc, nullptr, &readback_tex_)))
            return false;

        readback_fmt_    = typeless;
        readback_width_  = alloc_w;
        readback_height_ = alloc_h;
    }

    real_ctx->CopySubresourceRegion(readback_tex_, 0, 0, 0, 0, src, src_sub, src_box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = real_ctx->Map(readback_tex_, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        VSTC_WARN("Shadow", "ReadbackFallback Map(READ) failed hr=0x%08x", hr);
        return false;
    }

    CompactBCnSurface(
        static_cast<const uint8_t*>(mapped.pData),
        mapped.RowPitch,
        fmt,
        width,
        height,
        out_compact,
        out_pitch);

    real_ctx->Unmap(readback_tex_, 0);
    return true;
}

void StagingShadowTracker::Shutdown() {
    std::lock_guard lock(mutex_);
    active_maps_.clear();
    shadows_.clear();
    if (readback_tex_) {
        readback_tex_->Release();
        readback_tex_ = nullptr;
    }
    readback_fmt_    = DXGI_FORMAT_UNKNOWN;
    readback_width_  = 0;
    readback_height_ = 0;
}

} // namespace vstc
