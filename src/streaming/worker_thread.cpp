// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Background LZ4 decode + async tex_full creation
// ═══════════════════════════════════════════════════════════════════
#include "streaming/worker_thread.h"

#include <chrono>
#include <mutex>

#include <dxgi1_4.h>
#include <lz4.h>
#include <xxhash.h>

#include "codec/bcn_cpu_codec.h"
#include "codec/neural_latent_codec.h"
#include "core/bcn_utils.h"
#include "core/vstc_log.h"
#include "core/vstc_settings.h"
#include "gpu/dx12_compute_backend.h"
#include "pak/ntcpak_archive.h"
#include "streaming/lz4_cache.h"
#include "streaming/pinned_pool.h"

namespace vstc {

namespace {

D3D11_SHADER_RESOURCE_VIEW_DESC MakeDefaultTexture2DSRVDesc(const D3D11_TEXTURE2D_DESC& tex_desc) noexcept {
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format                    = tex_desc.Format;
    d.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MostDetailedMip = 0;
    d.Texture2D.MipLevels       = tex_desc.MipLevels;
    return d;
}

float QueryElapsedMs(LARGE_INTEGER t0) noexcept {
    LARGE_INTEGER t1{}, freq{};
    ::QueryPerformanceCounter(&t1);
    ::QueryPerformanceFrequency(&freq);
    if (freq.QuadPart <= 0 || t1.QuadPart <= t0.QuadPart) return 0.0f;
    return static_cast<float>(
        static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart));
}

} // namespace

bool WorkerThread::Start(
    ID3D11Device*          real_device,
    PinnedPool*            pinned_pool,
    const NtcPakArchive*   pak_archive,
    DX12ComputeBackend*    dx12_backend,
    const RuntimeSettings* settings,
    bool                   nodx12_mode)
{
    if (!real_device || !pinned_pool) return false;
    device_      = real_device;
    pinned_pool_ = pinned_pool;
    pak_archive_ = pak_archive;
    dx12_        = dx12_backend;
    settings_    = settings;
    nodx12_mode_ = nodx12_mode;
    pak_hits_.store(0, std::memory_order_relaxed);
    pak_gpu_hits_.store(0, std::memory_order_relaxed);
    pak_cpu_hits_.store(0, std::memory_order_relaxed);
    pak_lz4_hits_.store(0, std::memory_order_relaxed);
    lz4_fallbacks_.store(0, std::memory_order_relaxed);
    channel_a_count_.store(0, std::memory_order_relaxed);
    channel_b_count_.store(0, std::memory_order_relaxed);
    last_gpu_ms_.store(0.0f, std::memory_order_relaxed);
    last_cpu_ms_.store(0.0f, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread(&WorkerThread::ThreadFunc, this);
    return true;
}

void WorkerThread::Stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel))
        return;
    wake_cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

void WorkerThread::ThreadFunc() {
    ::SetThreadDescription(::GetCurrentThread(), L"VStream-NTC DecodeWorker");

    while (running_.load(std::memory_order_acquire)) {
        UpgradeRequest req{};
        if (!request_ring_.try_pop(req)) {
            std::unique_lock lock(wake_mutex_);
            wake_cv_.wait_for(lock, std::chrono::milliseconds(4), [this] {
                return !running_.load(std::memory_order_acquire) || !request_ring_.empty();
            });
            continue;
        }
        ProcessRequest(req);
    }
}

void WorkerThread::ProcessRequest(const UpgradeRequest& req) {
    UpgradeResult res{};
    res.texture = req.texture;

    auto push_result = [&](bool ok) {
        res.success = ok;
        // Bounded spin if result ring is momentarily full while shutting down
        while (!result_ring_.try_push(res)) {
            if (!running_.load(std::memory_order_acquire)) {
                for (uint32_t i = 0; i < res.view_count; ++i) {
                    if (res.srv_fulls[i]) res.srv_fulls[i]->Release();
                }
                if (res.tex_full)    res.tex_full->Release();
                if (res.pinned_slot) pinned_pool_->Release(res.pinned_slot);
                if (res.heap_mip0) {
                    delete[] res.heap_mip0;
                    res.heap_mip0 = nullptr;
                }
                return;
            }
            std::this_thread::yield();
        }
    };

    ManagedTexture* tex = req.texture;
    if (!tex ||
        tex->ref_count.load(std::memory_order_acquire) <= 1 ||
        tex->state.load(std::memory_order_acquire) != TextureState::Upgrading ||
        !tex->CanPromote())
    {
        push_result(false);
        return;
    }

    D3D11_TEXTURE2D_DESC full_desc = tex->original_desc;
    full_desc.Usage          = D3D11_USAGE_DEFAULT;
    full_desc.CPUAccessFlags = 0;
    const uint32_t mip0_bytes = bcn::SliceSize(full_desc.Format, full_desc.Width, full_desc.Height);
    if (mip0_bytes == 0) {
        push_result(false);
        return;
    }
    res.mip0_bytes = mip0_bytes;

    ID3D11Texture2D* tex_full = nullptr;
    PinnedSlot*      slot     = nullptr;
    uint8_t*         heap_buf = nullptr;
    bool             decoded  = false;

    auto acquire_pinned = [&]() -> PinnedSlot* {
        PinnedSlot* s = nullptr;
        while (!(s = pinned_pool_->Acquire())) {
            if (!running_.load(std::memory_order_acquire) ||
                tex->state.load(std::memory_order_acquire) != TextureState::Upgrading)
            {
                return nullptr;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return s;
    };

    // ── Tier 1: .ntcpak memory-mapped cold archive ────────────────
    const bool force_lz4 = settings_ && (settings_->preferred_codec == PreferredColdCodec::ForceLz4);
    NtcPakLookupResult pak_hit{};
    if (!tex->is_downsampled_mip1 && !force_lz4 && pak_archive_ && pak_archive_->IsMounted() &&
        tex->fingerprint != 0 && pak_archive_->Lookup(tex->fingerprint, pak_hit) && pak_hit.entry)
    {
        const uint32_t actual_hash = ::XXH32(pak_hit.payload, pak_hit.payload_size, 0x56535443u);
        const bool payload_intact = (pak_hit.entry->payload_xxh32 == 0) ||
                                    (actual_hash == pak_hit.entry->payload_xxh32);
        const auto cid = static_cast<ColdCodecId>(pak_hit.entry->codec_id);
        const bool is_gpu_codec = payload_intact &&
                                  (cid == ColdCodecId::VstcNeuralLatent || cid == ColdCodecId::NvidiaRtxNtc);

        // Channel A: GPU decode directly into SHARED_NTHANDLE tex_full when DX12 is enabled & supported
        const bool dx12_ready = !nodx12_mode_ && dx12_ && dx12_->IsReady();
        if (is_gpu_codec && dx12_ready && dx12_->SupportsChannelA(full_desc.Format)) {
            D3D11_TEXTURE2D_DESC ch_a_desc = full_desc;
            ch_a_desc.MiscFlags |= (D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED);

            ID3D11Texture2D* shared_tex = nullptr;
            if (SUCCEEDED(device_->CreateTexture2D(&ch_a_desc, nullptr, &shared_tex)) && shared_tex) {
                IDXGIResource1* dxgi_res = nullptr;
                HANDLE          nt_handle = nullptr;
                if (SUCCEEDED(shared_tex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&dxgi_res))) && dxgi_res) {
                    if (SUCCEEDED(dxgi_res->CreateSharedHandle(
                            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &nt_handle)) && nt_handle)
                    {
                        ColdDecodeRequest dreq{};
                        dreq.fingerprint         = tex->fingerprint;
                        dreq.format              = full_desc.Format;
                        dreq.width               = full_desc.Width;
                        dreq.height              = full_desc.Height;
                        dreq.mip_levels          = static_cast<uint16_t>(full_desc.MipLevels);
                        dreq.codec_id            = cid;
                        dreq.payload             = pak_hit.payload;
                        dreq.payload_size        = pak_hit.payload_size;
                        dreq.unpacked_mip0_bytes = pak_hit.entry->unpacked_mip0_bytes;
                        dreq.shared_dst_tex      = shared_tex;
                        dreq.shared_tex_handle   = nt_handle;

                        const ColdDecodeResult dres = dx12_->DecodeToBCn(dreq, nullptr, 0);
                        ::CloseHandle(nt_handle);

                        if (dres.success && dres.used_channel_a) {
                            tex_full              = shared_tex;
                            res.used_channel_a    = true;
                            res.dx12_fence_val    = dres.fence_value;
                            res.gpu_codec_ms      = dres.gpu_elapsed_ms;
                            res.max_gpu_submit_ms = dres.max_submit_ms;
                            decoded               = true;
                            last_gpu_ms_.store(dres.gpu_elapsed_ms, std::memory_order_release);
                            pak_hits_.fetch_add(1, std::memory_order_relaxed);
                            pak_gpu_hits_.fetch_add(1, std::memory_order_relaxed);
                            channel_a_count_.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    dxgi_res->Release();
                }
                if (!decoded) {
                    shared_tex->Release();
                }
            }
        }

        // Channel B: GPU decode / CPU AVX2 neural decode / .ntcpak LZ4 -> Pinned RAM (<=16MB) or Heap (<=64MB) -> DX11 StagingPool
        if (!decoded && payload_intact && mip0_bytes <= config::kMaxSingleMipSliceBytes) {
            uint8_t* dst_ptr = nullptr;
            uint32_t dst_cap = 0;
            if (mip0_bytes <= config::kPinnedSlotBytes) {
                slot = acquire_pinned();
                if (!slot) {
                    push_result(false);
                    return;
                }
                dst_ptr = slot->data;
                dst_cap = slot->capacity;
            } else {
                heap_buf = new (std::nothrow) uint8_t[mip0_bytes];
                if (!heap_buf) {
                    push_result(false);
                    return;
                }
                dst_ptr = heap_buf;
                dst_cap = mip0_bytes;
            }

            if (dst_ptr && mip0_bytes <= dst_cap) {
                if (is_gpu_codec && dx12_ready) {
                    ColdDecodeRequest dreq{};
                    dreq.fingerprint         = tex->fingerprint;
                    dreq.format              = full_desc.Format;
                    dreq.width               = full_desc.Width;
                    dreq.height              = full_desc.Height;
                    dreq.mip_levels          = static_cast<uint16_t>(full_desc.MipLevels);
                    dreq.codec_id            = cid;
                    dreq.payload             = pak_hit.payload;
                    dreq.payload_size        = pak_hit.payload_size;
                    dreq.unpacked_mip0_bytes = pak_hit.entry->unpacked_mip0_bytes;

                    const ColdDecodeResult dres = dx12_->DecodeToBCn(dreq, dst_ptr, dst_cap);
                    if (dres.success && dres.bytes_written == mip0_bytes) {
                        res.gpu_codec_ms      = dres.gpu_elapsed_ms;
                        res.max_gpu_submit_ms = dres.max_submit_ms;
                        decoded               = true;
                        last_gpu_ms_.store(dres.gpu_elapsed_ms, std::memory_order_release);
                        pak_hits_.fetch_add(1, std::memory_order_relaxed);
                        pak_gpu_hits_.fetch_add(1, std::memory_order_relaxed);
                        channel_b_count_.fetch_add(1, std::memory_order_relaxed);
                    }
                }

                // CPU AVX2 Neural Decode + fast BCn encode (`NoDx12` mode OR DX12 pool limit fallback)
                if (!decoded && cid == ColdCodecId::VstcNeuralLatent) {
                    LARGE_INTEGER t0{};
                    ::QueryPerformanceCounter(&t0);
                    VnlGpuHeader vnl_hdr{};
                    if (UnpackNeuralLatentToGpuBlob(pak_hit.payload, pak_hit.payload_size, cpu_vnl_scratch_, vnl_hdr) &&
                        vnl_hdr.width == full_desc.Width && vnl_hdr.height == full_desc.Height &&
                        DecodeNeuralLatentGpuBlobFast(
                            cpu_vnl_scratch_.data(),
                            static_cast<uint32_t>(cpu_vnl_scratch_.size()),
                            cpu_rgba_scratch_) &&
                        EncodeRGBA8ToBCnCPU(
                            full_desc.Format, full_desc.Width, full_desc.Height,
                            cpu_rgba_scratch_.data(), cpu_bcn_scratch_) &&
                        cpu_bcn_scratch_.size() == mip0_bytes)
                    {
                        std::memcpy(dst_ptr, cpu_bcn_scratch_.data(), mip0_bytes);
                        const float cpu_ms = QueryElapsedMs(t0);
                        last_cpu_ms_.store(cpu_ms, std::memory_order_release);
                        decoded = true;
                        pak_hits_.fetch_add(1, std::memory_order_relaxed);
                        pak_cpu_hits_.fetch_add(1, std::memory_order_relaxed);
                        channel_b_count_.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (!decoded && cid == ColdCodecId::Lz4RawBCn) {
                    LARGE_INTEGER t0{};
                    ::QueryPerformanceCounter(&t0);
                    const int dec = ::LZ4_decompress_safe(
                        reinterpret_cast<const char*>(pak_hit.payload),
                        reinterpret_cast<char*>(dst_ptr),
                        static_cast<int>(pak_hit.payload_size),
                        static_cast<int>(mip0_bytes));
                    if (dec == static_cast<int>(mip0_bytes)) {
                        const float cpu_ms = QueryElapsedMs(t0);
                        last_cpu_ms_.store(cpu_ms, std::memory_order_release);
                        decoded = true;
                        pak_hits_.fetch_add(1, std::memory_order_relaxed);
                        pak_lz4_hits_.fetch_add(1, std::memory_order_relaxed);
                        channel_b_count_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (!decoded) {
                if (slot) {
                    pinned_pool_->Release(slot);
                    slot = nullptr;
                }
                if (heap_buf) {
                    delete[] heap_buf;
                    heap_buf = nullptr;
                }
            }
        }
    }

    // ── Tier 2: Phase 1 LZ4 System RAM Cache Fallback ─────────────
    if (!decoded && tex->mip0_ready.load(std::memory_order_acquire)) {
        const uint32_t expected_size = tex->mip0_cache.uncompressed_size;
        if (expected_size == mip0_bytes) {
            if (expected_size <= config::kPinnedSlotBytes) {
                slot = acquire_pinned();
                if (!slot) {
                    push_result(false);
                    return;
                }
                if (expected_size <= slot->capacity) {
                    const uint32_t dec_bytes = LZ4Cache::DecompressMip0(*tex, slot->data, slot->capacity);
                    if (dec_bytes == expected_size) {
                        decoded = true;
                        lz4_fallbacks_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (!decoded) {
                    pinned_pool_->Release(slot);
                    slot = nullptr;
                }
            } else if (expected_size <= config::kMaxSingleMipSliceBytes) {
                heap_buf = new (std::nothrow) uint8_t[expected_size];
                if (heap_buf) {
                    const uint32_t dec_bytes = LZ4Cache::DecompressMip0(*tex, heap_buf, expected_size);
                    if (dec_bytes == expected_size) {
                        decoded = true;
                        lz4_fallbacks_.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        delete[] heap_buf;
                        heap_buf = nullptr;
                    }
                }
            }
        }
    }

    // ── Tier 3: Neither .ntcpak nor LZ4 succeeded -> retain tex_low ─
    if (!decoded) {
        push_result(false);
        return;
    }

    if (!tex_full) {
        HRESULT hr = device_->CreateTexture2D(&full_desc, nullptr, &tex_full);
        if (FAILED(hr) || !tex_full) {
            VSTC_WARN("Worker", "CreateTexture2D(tex_full) failed hr=0x%08x (tex id=%u)", hr, tex->id);
            if (slot) pinned_pool_->Release(slot);
            if (heap_buf) {
                delete[] heap_buf;
                heap_buf = nullptr;
            }
            push_result(false);
            return;
        }
    }

    // Create srv_full matching every SRVBinding attached to this ManagedTexture
    {
        std::lock_guard lock(tex->srv_mutex);
        const std::size_t count = std::min<std::size_t>(tex->srv_bindings.size(), config::kMaxViewsPerTexture);
        for (std::size_t i = 0; i < count; ++i) {
            SRVBinding* b = tex->srv_bindings[i].get();
            D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = b->has_desc
                ? b->original_desc
                : MakeDefaultTexture2DSRVDesc(full_desc);

            ID3D11ShaderResourceView* srv_full = nullptr;
            const HRESULT hr = device_->CreateShaderResourceView(tex_full, b->has_desc ? &srv_desc : nullptr, &srv_full);
            if (FAILED(hr) || !srv_full) {
                VSTC_WARN("Worker", "CreateShaderResourceView(srv_full) failed hr=0x%08x", hr);
                for (uint32_t j = 0; j < res.view_count; ++j) {
                    res.srv_fulls[j]->Release();
                    res.srv_fulls[j] = nullptr;
                }
                res.view_count = 0;
                tex_full->Release();
                if (slot) pinned_pool_->Release(slot);
                if (heap_buf) {
                    delete[] heap_buf;
                    heap_buf = nullptr;
                }
                push_result(false);
                return;
            }
            res.bindings[res.view_count]  = b;
            res.srv_fulls[res.view_count] = srv_full;
            ++res.view_count;
        }
    }

    res.tex_full        = tex_full;
    res.pinned_slot     = slot;
    res.heap_mip0       = heap_buf;
    res.heap_mip0_bytes = heap_buf ? mip0_bytes : 0u;
    push_result(true);
}

} // namespace vstc
