// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Global coordinator implementation
// ═══════════════════════════════════════════════════════════════════
#include "core/vstc_core.h"

#include <Psapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_set>

#include "codec/bcn_cpu_codec.h"
#include "core/bcn_utils.h"
#include "core/vstc_log.h"
#include "dump/dds_io.h"
#include "entry/d3d11_proxy_entry.h"
#include "streaming/lz4_cache.h"

namespace vstc {

namespace {

enum class FilterOutcome : uint8_t {
    Managed,
    SkipSize,
    SkipBindUsage,
    SkipBcn,
    SkipMips,
    SkipOther,
};

const char* OutcomeName(FilterOutcome o) noexcept {
    switch (o) {
        case FilterOutcome::SkipSize:      return "size";
        case FilterOutcome::SkipBindUsage: return "bind_usage";
        case FilterOutcome::SkipBcn:       return "format";
        case FilterOutcome::SkipMips:      return "mips";
        case FilterOutcome::SkipOther:     return "other";
        default:                           return "managed";
    }
}

FilterOutcome ClassifyTexture2D(const D3D11_TEXTURE2D_DESC& desc) noexcept {
    if (desc.Width < config::kMinManagedWidth ||
        desc.Height < config::kMinManagedHeight ||
        std::max(desc.Width, desc.Height) < config::kMinManagedLongEdge)
        return FilterOutcome::SkipSize;

    constexpr UINT kDisallowedBind =
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS;
    if ((desc.BindFlags & kDisallowedBind) != 0 ||
        (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
        (desc.Usage != D3D11_USAGE_DEFAULT && desc.Usage != D3D11_USAGE_IMMUTABLE))
    {
        return FilterOutcome::SkipBindUsage;
    }

    if (!bcn::IsSupportedBCn(desc.Format))
        return FilterOutcome::SkipBcn;

    if (desc.MipLevels < config::kMinMipLevels)
        return FilterOutcome::SkipMips;

    // Require multiples of 8 so tex_low (Width>>1, Height>>1) remains a multiple of 4 (D3D11 BCn rule).
    // Disallow tiled/shared/GDI/genmips resources whose subresource layout or external ownership cannot be proxied.
    // Ensure Mip 0 fits inside max slice cap (up to 64 MB -> covers 8192x8192 BC2/BC7 mips=14).
    constexpr UINT kDisallowedMisc =
        D3D11_RESOURCE_MISC_GENERATE_MIPS |
        D3D11_RESOURCE_MISC_SHARED |
        D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
        D3D11_RESOURCE_MISC_GDI_COMPATIBLE |
        D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
        D3D11_RESOURCE_MISC_TILE_POOL |
        D3D11_RESOURCE_MISC_TILED |
        D3D11_RESOURCE_MISC_TEXTURECUBE;
    if ((desc.Width % 8u) != 0 || (desc.Height % 8u) != 0 ||
        desc.ArraySize != config::kRequiredArraySize ||
        desc.SampleDesc.Count != config::kRequiredSampleCount ||
        (desc.MiscFlags & kDisallowedMisc) != 0 ||
        bcn::SliceSize(desc.Format, desc.Width, desc.Height) > config::kMaxSingleMipSliceBytes)
    {
        return FilterOutcome::SkipOther;
    }
    return FilterOutcome::Managed;
}

uint32_t ComputeTdrCooldownFrames(float measured_ms, float budget_ms) noexcept {
    if (budget_ms <= 0.0f || measured_ms <= budget_ms) return 0u;
    const uint32_t ratio = static_cast<uint32_t>(std::ceil(measured_ms / budget_ms));
    return std::clamp(ratio * 2u, 3u, 8u);
}

void LogLargeSkippedSampleIfInteresting(const D3D11_TEXTURE2D_DESC& desc, FilterOutcome reason) {
    if (reason == FilterOutcome::Managed ||
        reason == FilterOutcome::SkipSize)
    {
        return;
    }
    if (reason == FilterOutcome::SkipBindUsage && !bcn::IsSupportedBCn(desc.Format)) {
        return;
    }

    static std::atomic<uint32_t> s_count{0};
    if (s_count.load(std::memory_order_relaxed) >= 32u) return;

    static std::mutex s_mu;
    static std::unordered_set<uint64_t> s_seen;

    const uint64_t key =
        (static_cast<uint64_t>(desc.Width & 0xFFFFu) << 48) |
        (static_cast<uint64_t>(desc.Height & 0xFFFFu) << 32) |
        (static_cast<uint64_t>(static_cast<uint32_t>(desc.Format) & 0xFFu) << 24) |
        (static_cast<uint64_t>(desc.MipLevels & 0xFFu) << 16) |
        (static_cast<uint64_t>(desc.ArraySize & 0xFFu) << 8) |
        static_cast<uint64_t>(reason);

    {
        std::lock_guard lock(s_mu);
        if (s_seen.size() >= 32u || !s_seen.insert(key).second)
            return;
        s_count.store(static_cast<uint32_t>(s_seen.size()), std::memory_order_relaxed);
    }

    VSTC_LOG("SkipSample",
             "%ux%u fmt=%u mips=%u arr=%u smp=%u bind=0x%x usage=%u misc=0x%x reason=%s",
             desc.Width, desc.Height, static_cast<unsigned>(desc.Format),
             desc.MipLevels, desc.ArraySize, desc.SampleDesc.Count,
             desc.BindFlags, static_cast<unsigned>(desc.Usage),
             desc.MiscFlags, OutcomeName(reason));
}

} // namespace

// ── SRVLifetimeSentinel ───────────────────────────────────────────

void SRVLifetimeSentinel::OnDestroyed() {
    if (!core_ || !binding_) return;
    core_->SrvMap().Remove(binding_->srv_low);
    core_->ReleaseManagedRef(binding_->owner);
}

// ── Texture management gate ───────────────────────────────────────

bool VSTCCore::ShouldManage(const D3D11_TEXTURE2D_DESC& desc) noexcept {
    return ClassifyTexture2D(desc) == FilterOutcome::Managed;
}

bool VSTCCore::CanManageMip1(const D3D11_TEXTURE2D_DESC& desc, bool has_initial_data) const noexcept {
    if (!settings_.manage_mip1 || !has_initial_data || !HasColdComputeReady())
        return false;
    if (desc.MipLevels != 1u ||
        desc.ArraySize != config::kRequiredArraySize ||
        desc.SampleDesc.Count != config::kRequiredSampleCount ||
        desc.Usage != D3D11_USAGE_IMMUTABLE ||
        desc.BindFlags != D3D11_BIND_SHADER_RESOURCE ||
        desc.MiscFlags != 0u)
    {
        return false;
    }
    if (!bcn::IsSupportedBCn(desc.Format))
        return false;
    if (desc.Width < config::kMinManagedWidth || desc.Height < config::kMinManagedHeight)
        return false;
    if (std::max(desc.Width, desc.Height) < settings_.mip1_min_dim)
        return false;
    if ((desc.Width % 8u) != 0u || (desc.Height % 8u) != 0u)
        return false;

    const uint64_t slice_bytes = bcn::SliceSize(desc.Format, desc.Width, desc.Height);
    if (slice_bytes == 0 || slice_bytes > config::kMaxSingleMipSliceBytes)
        return false;

    if (total_lz4_ram_bytes_.load(std::memory_order_acquire) >= settings_.lz4_ram_budget_bytes)
        return false;

    return true;
}

bool VSTCCore::CanManageStaticArrayOrRgba8(
    const D3D11_TEXTURE2D_DESC& desc,
    bool                        has_initial_data) const noexcept
{
    if (!has_initial_data)
        return false;
    if (desc.Width < config::kMinManagedWidth ||
        desc.Height < config::kMinManagedHeight ||
        std::max(desc.Width, desc.Height) < config::kMinManagedLongEdge)
        return false;
    if (desc.MipLevels < config::kMinMipLevels)
        return false;
    if (desc.SampleDesc.Count != config::kRequiredSampleCount)
        return false;
    if (desc.BindFlags != D3D11_BIND_SHADER_RESOURCE)
        return false;
    if (desc.Usage != D3D11_USAGE_IMMUTABLE && desc.Usage != D3D11_USAGE_DEFAULT)
        return false;
    if (desc.MiscFlags != 0u)
        return false;

    const bool is_bcn   = bcn::IsSupportedBCn(desc.Format);
    const bool is_rgba8 = bcn::IsSupportedStaticRGBA8(desc.Format);
    if (!is_bcn && !is_rgba8)
        return false;

    if (is_bcn) {
        if (!settings_.manage_tex_arrays)
            return false;
        if (desc.ArraySize <= config::kRequiredArraySize ||
            desc.ArraySize > config::kMaxManagedArraySize)
            return false;
        if ((desc.Width % 8u) != 0u || (desc.Height % 8u) != 0u)
            return false;
        return true;
    }

    // Static multi-mip RGBA8 (ArraySize >= 1)
    if (!settings_.manage_rgba8)
        return false;
    if (desc.ArraySize < 1u || desc.ArraySize > config::kMaxManagedArraySize)
        return false;
    if ((desc.Width % 2u) != 0u || (desc.Height % 2u) != 0u)
        return false;
    return true;
}

bool VSTCCore::CheckAndRecordManage(
    const D3D11_TEXTURE2D_DESC& desc,
    bool                        has_initial_data,
    bool*                       out_is_mip1) noexcept
{
    if (out_is_mip1) *out_is_mip1 = false;
    stats_.total_tex2d.fetch_add(1, std::memory_order_relaxed);
    const FilterOutcome outcome = ClassifyTexture2D(desc);
    switch (outcome) {
        case FilterOutcome::Managed:
            stats_.managed.fetch_add(1, std::memory_order_relaxed);
            return true;
        case FilterOutcome::SkipSize:
            stats_.skip_size.fetch_add(1, std::memory_order_relaxed);
            return false;
        case FilterOutcome::SkipBindUsage:
            stats_.skip_bind_usage.fetch_add(1, std::memory_order_relaxed);
            return false;
        case FilterOutcome::SkipBcn:
            if (CanManageStaticArrayOrRgba8(desc, has_initial_data)) {
                stats_.managed.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            stats_.skip_bcn.fetch_add(1, std::memory_order_relaxed);
            LogLargeSkippedSampleIfInteresting(desc, outcome);
            return false;
        case FilterOutcome::SkipMips:
            if (CanManageMip1(desc, has_initial_data)) {
                stats_.managed.fetch_add(1, std::memory_order_relaxed);
                stats_.managed_mip1.fetch_add(1, std::memory_order_relaxed);
                if (out_is_mip1) *out_is_mip1 = true;
                return true;
            }
            stats_.skip_mips.fetch_add(1, std::memory_order_relaxed);
            LogLargeSkippedSampleIfInteresting(desc, outcome);
            return false;
        case FilterOutcome::SkipOther:
        default:
            if (CanManageStaticArrayOrRgba8(desc, has_initial_data)) {
                stats_.managed.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            stats_.skip_other.fetch_add(1, std::memory_order_relaxed);
            LogLargeSkippedSampleIfInteresting(desc, outcome);
            return false;
    }
}

// ── Lifecycle ─────────────────────────────────────────────────────

namespace {

void PurgeDcsTerrainStandbyCache() noexcept {
    std::error_code ec;
    std::filesystem::path dll_dir = std::filesystem::path(GetDllDirectory()).lexically_normal();
    if (dll_dir.filename().empty()) {
        dll_dir = dll_dir.parent_path();
    }
    const std::filesystem::path dcs_root = dll_dir.parent_path();
    const std::filesystem::path terrains_dir = dcs_root / L"Mods" / L"terrains";
    if (!std::filesystem::is_directory(terrains_dir, ec)) {
        return;
    }

    LARGE_INTEGER freq{}, t0{}, t1{};
    ::QueryPerformanceFrequency(&freq);
    ::QueryPerformanceCounter(&t0);

    uint32_t purged_count = 0;
    const wchar_t* kSubDirs[3] = {L"surface", L"Map", L"Scenes"};

    auto is_terrain_blob_ext = [](const std::filesystem::path& ext_p) noexcept -> bool {
        std::wstring ext = ext_p.wstring();
        for (wchar_t& ch : ext) {
            if (ch >= L'A' && ch <= L'Z') {
                ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
            }
        }
        return ext == L".surface5" || ext == L".sup5" || ext == L".ng5" || ext == L".scn5";
    };

    for (const auto& terrain_entry : std::filesystem::directory_iterator(terrains_dir, ec)) {
        if (ec || !terrain_entry.is_directory(ec)) continue;
        for (const wchar_t* sub : kSubDirs) {
            const std::filesystem::path sub_dir = terrain_entry.path() / sub;
            if (!std::filesystem::is_directory(sub_dir, ec)) continue;
            for (const auto& file_entry : std::filesystem::directory_iterator(sub_dir, ec)) {
                if (ec || !file_entry.is_regular_file(ec)) continue;
                const std::filesystem::path& p = file_entry.path();
                if (!is_terrain_blob_ext(p.extension())) continue;

                HANDLE h = ::CreateFileW(
                    p.c_str(),
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_NO_BUFFERING,
                    nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    ::CloseHandle(h);
                    ++purged_count;
                }
            }
        }
    }

    if (purged_count > 0) {
        ::QueryPerformanceCounter(&t1);
        const double ms = (freq.QuadPart > 0)
            ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
            : 0.0;
        VSTC_LOG("TerrainGuard", "Purged standby RAM cache for %u DCS terrain files (%.2f ms)",
                 purged_count, ms);
    }
}

} // namespace

bool VSTCCore::Init(ID3D11Device* real_device, ID3D11DeviceContext* real_context) {
    if (initialised_) return true;
    if (!real_device || !real_context) return false;

    entry::RearmCrashObserverVEH();

    real_device_  = real_device;
    real_context_ = real_context;
    frame_counter_.store(0, std::memory_order_relaxed);
    in_flight_upgrades_.store(0, std::memory_order_relaxed);
    active_deferred_binders_.store(0, std::memory_order_relaxed);
    upgrade_paused_.store(false, std::memory_order_relaxed);
    has_deferred_hints_.store(false, std::memory_order_relaxed);
    last_vram_fraction_.store(0.0, std::memory_order_relaxed);
    total_lz4_ram_bytes_.store(0, std::memory_order_relaxed);
    last_downsample_ms_.store(0.0f, std::memory_order_relaxed);
    downsample_count_.store(0, std::memory_order_relaxed);
    lru_cooldown_active_ = false;
    completed_gpu_frame_ = 0;
    paused_frames_   = 0;
    gpu_ts_pending_  = false;
    last_upload_ms_  = 0.0f;
    total_upgrades_  = 0;
    total_evictions_ = 0;
    for (auto& fs : frame_fences_) {
        fs = {};
    }

    LARGE_INTEGER freq{}, now{};
    ::QueryPerformanceFrequency(&freq);
    ::QueryPerformanceCounter(&now);
    qpc_freq_              = static_cast<uint64_t>(std::max<LONGLONG>(1, freq.QuadPart));
    last_log_qpc_          = static_cast<uint64_t>(now.QuadPart);
    last_log_frame_        = 0;
    accum_pre_present_qpc_ = 0;
    prev_f9_down_          = false;
    active_slice_          = {};

    settings_ = LoadRuntimeSettings();
    lru_.SetWatermarks(settings_.vram_high_watermark, settings_.vram_low_watermark);
    last_real_present_qpc_.store(0, std::memory_order_relaxed);
    vr_tick_busy_.clear(std::memory_order_relaxed);

    vram_.Init(real_device_);

    if (!pinned_.Init()) {
        VSTC_ERROR("Core", "PinnedPool initialization failed");
        return false;
    }
    if (!staging_.Init(real_device_)) {
        VSTC_ERROR("Core", "StagingPool initialization failed");
        return false;
    }

    real_context_->QueryInterface(__uuidof(ID3D11DeviceContext4),
                                  reinterpret_cast<void**>(real_context4_.ReleaseAndGetAddressOf()));

    if (settings_.purge_terrain_cache) {
        PurgeDcsTerrainStandbyCache();
    }

    if (!settings_.pak_path.empty() && std::filesystem::exists(settings_.pak_path)) {
        if (pak_archive_.Mount(settings_.pak_path, settings_.pak_mmap)) {
            VSTC_LOG("Pak", "Mounted %ls (%u assets, %.2f MB file, %.2f MB RAM index, mmap=%s)",
                     settings_.pak_path.c_str(),
                     pak_archive_.EntryCount(),
                     static_cast<double>(pak_archive_.FileBytes()) / (1024.0 * 1024.0),
                     static_cast<double>(pak_archive_.IndexBytes()) / (1024.0 * 1024.0),
                     pak_archive_.IsPayloadMapped() ? "ON" : "OFF");
        } else {
            VSTC_WARN("Pak", "Failed to mount %ls (continuing with LZ4 fallback)", settings_.pak_path.c_str());
        }
    }

    BackendMode resolved_backend = settings_.backend_mode;
    if (!settings_.enable_gpu_backend || resolved_backend == BackendMode::Auto) {
        // Empirical RTX 3050 3-way benchmark winner: Auto -> NoDx12
        // (0 MB DX12 overhead, -110.5 MB cold VRAM vs Legacy DX12, +91.7% panning FPS, 46.0 dB on real 4K MSFS .ntcpak)
        resolved_backend = BackendMode::NoDx12;
    }

    if (resolved_backend == BackendMode::Dx12) {
        if (dx12_backend_.Init(real_device_, settings_.channel_mode, settings_.libntc_path)) {
            active_backend_ = BackendMode::Dx12;
        } else {
            active_backend_ = BackendMode::NoDx12;
        }
    } else {
        active_backend_ = BackendMode::NoDx12;
    }

    dumper_.Init(settings_.dump_dir, settings_.dump_quota_bytes, settings_.dump_enabled_at_start);

    // Create GPU timestamp & per-frame event fence queries (best-effort)
    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    real_device_->CreateQuery(&qd, &gpu_ts_disjoint_);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    real_device_->CreateQuery(&qd, &gpu_ts_begin_);
    real_device_->CreateQuery(&qd, &gpu_ts_end_);
    qd.Query = D3D11_QUERY_EVENT;
    for (auto& fs : frame_fences_) {
        real_device_->CreateQuery(&qd, &fs.query);
    }

    worker_.Start(real_device_, &pinned_, &pak_archive_,
                  UseNoDx12() ? nullptr : &dx12_backend_, &settings_, UseNoDx12());
    initialised_ = true;
    StartWatchdog();

    VSTC_LOG("Core", "VStream-NTC initialized (Backend=%s, High=%.0f%%, Low=%.0f%%, Mip1Min=%u, TexArr=%s, RGBA8=%s, VrTick=%s, Staging=%uMB, FrameBudget=%uMB, GpuBudget=%.1fms, PakAssets=%u, DX12=%s)",
             BackendName(),
             settings_.vram_high_watermark * 100.f,
             settings_.vram_low_watermark * 100.f,
             settings_.mip1_min_dim,
             settings_.manage_tex_arrays ? "ON" : "OFF",
             settings_.manage_rgba8 ? "ON" : "OFF",
             settings_.vr_flush_tick ? "ON" : "OFF",
             staging_.UsedBytes() / (1024u * 1024u),
             settings_.frame_budget_bytes / (1024u * 1024u),
             settings_.gpu_budget_ms,
             pak_archive_.EntryCount(),
             dx12_backend_.IsReady() ? (dx12_backend_.IsLegacyPoolMode() ? "ON(Legacy56MB)" : "ON(Slim24MB)") : "OFF");
    return true;
}

void VSTCCore::Shutdown() {
    if (!initialised_) return;
    initialised_ = false;
    StopWatchdog();

    worker_.Stop();

    if (real_context_) {
        real_context_->ClearState();
        real_context_->Flush();
    }

    UpgradeRequest req_dump{};
    while (worker_.Requests().try_pop(req_dump)) {}

    // Release any active partial slice + queued UpgradeResult resources not yet swapped in
    if (active_slice_.active) {
        pending_results_.push_front(active_slice_.res);
        active_slice_ = {};
    }
    UpgradeResult res{};
    while (worker_.Results().try_pop(res)) {
        pending_results_.push_back(res);
    }
    for (auto& pending : pending_results_) {
        for (uint32_t i = 0; i < pending.view_count; ++i) {
            if (pending.srv_fulls[i]) pending.srv_fulls[i]->Release();
        }
        if (pending.tex_full) pending.tex_full->Release();
        if (pending.pinned_slot) pinned_.Release(pending.pinned_slot);
        if (pending.heap_mip0) {
            delete[] pending.heap_mip0;
            pending.heap_mip0 = nullptr;
            pending.heap_mip0_bytes = 0;
        }
    }
    pending_results_.clear();

    // Flush remaining deferred COM objects
    deferred_.Flush();

    // Release managed GPU resources still registered
    registry_.ForEach([](ManagedTexture* tex) {
        std::lock_guard lock(tex->srv_mutex);
        for (auto& b : tex->srv_bindings) {
            if (auto* sf = b->srv_full.exchange(nullptr)) sf->Release();
        }
        if (auto* tf = tex->tex_full.exchange(nullptr)) tf->Release();
        if (tex->tex_low) {
            tex->tex_low->Release();
            tex->tex_low = nullptr;
        }
    });
    srv_map_.Clear();
    registry_.Clear();
    total_lz4_ram_bytes_.store(0, std::memory_order_relaxed);

    dumper_.Shutdown();
    dx12_backend_.Shutdown();
    real_context4_.Reset();
    shadow_.Shutdown();
    staging_.Shutdown();
    pinned_.Shutdown();
    pak_archive_.Unmount();
    vram_.Shutdown();

    if (gpu_ts_disjoint_) { gpu_ts_disjoint_->Release(); gpu_ts_disjoint_ = nullptr; }
    if (gpu_ts_begin_)    { gpu_ts_begin_->Release();    gpu_ts_begin_    = nullptr; }
    if (gpu_ts_end_)      { gpu_ts_end_->Release();      gpu_ts_end_      = nullptr; }
    for (auto& fs : frame_fences_) {
        if (fs.query) {
            fs.query->Release();
            fs.query = nullptr;
        }
        fs.pending = false;
        fs.frame   = 0;
    }
    entry::RegisterPrimarySwapChain(nullptr);

    VSTC_LOG("Core", "VStream-NTC shutdown complete");
}

// ── ManagedTexture intrusive refcounting ──────────────────────────

void VSTCCore::AddManagedRef(ManagedTexture* tex) noexcept {
    if (tex) tex->ref_count.fetch_add(1, std::memory_order_relaxed);
}

void VSTCCore::ReleaseManagedRef(ManagedTexture* tex) {
    if (!tex) return;
    const uint32_t rem = tex->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem != 0) return;

    const uint64_t frame = CurrentFrame();

    // Remove any remaining SRVMap entries and retire GPU resources safely
    {
        std::lock_guard lock(tex->srv_mutex);
        for (auto& b : tex->srv_bindings) {
            srv_map_.Remove(b->srv_low);
            if (auto* sf = b->srv_full.exchange(nullptr, std::memory_order_acq_rel)) {
                if (initialised_) deferred_.Enqueue(sf, frame);
                else              sf->Release();
            }
        }
    }

    if (auto* tf = tex->tex_full.exchange(nullptr, std::memory_order_acq_rel)) {
        const auto& orig = tex->original_desc;
        const uint64_t full_bytes = bcn::TotalMipChainSize64(
            orig.Format, orig.Width, orig.Height, orig.MipLevels) *
            std::max<uint64_t>(1ull, orig.ArraySize);
        if (initialised_) deferred_.Enqueue(tf, frame, full_bytes);
        else              tf->Release();
    }

    const uint32_t lz4_ram = tex->mip0_compressed_bytes.exchange(0, std::memory_order_acq_rel);
    if (lz4_ram > 0) {
        uint64_t prev = total_lz4_ram_bytes_.load(std::memory_order_relaxed);
        while (prev >= lz4_ram &&
               !total_lz4_ram_bytes_.compare_exchange_weak(
                   prev, prev - lz4_ram, std::memory_order_acq_rel, std::memory_order_relaxed))
        {}
    }

    if (tex->tex_low) {
        const auto& orig = tex->original_desc;
        const uint64_t arr = std::max<uint64_t>(1ull, orig.ArraySize);
        const uint64_t low_bytes = tex->is_downsampled_mip1
            ? (static_cast<uint64_t>(bcn::SliceSize(orig.Format, tex->low_width, tex->low_height)) * arr)
            : ((orig.MipLevels > 1u)
                ? (bcn::TotalMipChainSize64(orig.Format,
                                            bcn::MipWidth(orig.Width, 1),
                                            bcn::MipHeight(orig.Height, 1),
                                            orig.MipLevels - 1u) * arr)
                : 0ull);
        if (initialised_) deferred_.Enqueue(tex->tex_low, frame, low_bytes);
        else              tex->tex_low->Release();
        tex->tex_low = nullptr;
    }

    if (initialised_) {
        registry_.RetireManaged(tex, frame);
    } else {
        registry_.DestroyManaged(tex);
    }
}

bool VSTCCore::TryCompressAndTrackMip0(
    ManagedTexture* tex,
    const uint8_t*  mip0_data,
    uint32_t        mip0_bytes,
    uint32_t        row_pitch,
    bool            enforce_ram_budget) noexcept
{
    if (!tex || !mip0_data || mip0_bytes == 0)
        return false;

    if (enforce_ram_budget &&
        total_lz4_ram_bytes_.load(std::memory_order_acquire) >= settings_.lz4_ram_budget_bytes)
    {
        return false;
    }

    if (!LZ4Cache::CompressMip0(*tex, mip0_data, mip0_bytes, row_pitch))
        return false;

    const uint32_t comp_sz = tex->mip0_compressed_bytes.load(std::memory_order_acquire);
    const uint64_t after = total_lz4_ram_bytes_.fetch_add(comp_sz, std::memory_order_acq_rel) + comp_sz;
    if (enforce_ram_budget && after > settings_.lz4_ram_budget_bytes) {
        total_lz4_ram_bytes_.fetch_sub(comp_sz, std::memory_order_acq_rel);
        {
            std::lock_guard lock(tex->mip0_mutex);
            std::vector<uint8_t>().swap(tex->mip0_cache.data);
            tex->mip0_cache.uncompressed_size = 0;
        }
        tex->mip0_compressed_bytes.store(0, std::memory_order_release);
        tex->mip0_ready.store(false, std::memory_order_release);
        return false;
    }

    tex->mip0_ready.store(true, std::memory_order_release);
    return true;
}

void VSTCCore::DiscardTrackedMip0(ManagedTexture* tex) noexcept {
    if (!tex) return;
    const uint32_t lz4_ram = tex->mip0_compressed_bytes.exchange(0, std::memory_order_acq_rel);
    if (lz4_ram > 0) {
        uint64_t prev = total_lz4_ram_bytes_.load(std::memory_order_relaxed);
        while (prev >= lz4_ram &&
               !total_lz4_ram_bytes_.compare_exchange_weak(
                   prev, prev - lz4_ram, std::memory_order_acq_rel, std::memory_order_relaxed))
        {}
    }
    {
        std::lock_guard lock(tex->mip0_mutex);
        std::vector<uint8_t>().swap(tex->mip0_cache.data);
        tex->mip0_cache.uncompressed_size = 0;
    }
    tex->mip0_ready.store(false, std::memory_order_release);
}

const char* VSTCCore::BackendName() const noexcept {
    if (UseNoDx12()) return "nodx12";
    if (dx12_backend_.IsReady()) {
        return dx12_backend_.IsLegacyPoolMode() ? "dx12-legacy" : "dx12";
    }
    return "cpu-fallback";
}

bool VSTCCore::DownsampleColdMip(
    DXGI_FORMAT           fmt,
    uint32_t              src_w,
    uint32_t              src_h,
    uint32_t              low_w,
    uint32_t              low_h,
    uint32_t              div_shift,
    const uint8_t*        src_bcn,
    uint32_t              src_bytes,
    std::vector<uint8_t>& out_low_bcn,
    float*                out_ms)
{
    if (!UseNoDx12() && dx12_backend_.IsReady()) {
        return dx12_backend_.DownsampleBCnMip(
            fmt, src_w, src_h, low_w, low_h, div_shift, src_bcn, src_bytes, out_low_bcn, out_ms);
    }
    return DownsampleBCnCPU(
        fmt, src_w, src_h, low_w, low_h, div_shift, src_bcn, src_bytes, out_low_bcn, out_ms);
}

void VSTCCore::RecordDownsampleStats(float gpu_ms) noexcept {
    last_downsample_ms_.store(gpu_ms, std::memory_order_relaxed);
    downsample_count_.fetch_add(1, std::memory_order_relaxed);
}

bool VSTCCore::CanEnqueueTexture(const ManagedTexture* tex, uint64_t frame) const noexcept {
    if (!initialised_ || !tex || IsUpgradePaused())
        return false;
    const uint32_t max_dim = std::max(tex->original_desc.Width, tex->original_desc.Height);
    if (max_dim > settings_.max_promote_dim)
        return false;
    if (!tex->CanPromote())
        return false;
    const uint64_t now_ms = ::GetTickCount64();
    return lru_.CanPromoteAfterCooldown(
        tex, frame, now_ms, last_vram_fraction_.load(std::memory_order_relaxed));
}

// ── Hot-path upgrade enqueue ──────────────────────────────────────

void VSTCCore::TryEnqueueUpgrade(ManagedTexture* tex, uint64_t frame) noexcept {
    if (!CanEnqueueTexture(tex, frame))
        return;

    // Deduplicate concurrent/repeat hits before touching the ring
    if (tex->upgrade_queued.exchange(true, std::memory_order_acq_rel))
        return;

    // Cap in-flight upgrades to PinnedSlotCount so WorkerThread never stalls on PinnedPool
    if (in_flight_upgrades_.load(std::memory_order_acquire) >= config::kPinnedSlotCount) {
        tex->upgrade_queued.store(false, std::memory_order_release);
        return;
    }

    TextureState expected = TextureState::Cold_LowMip;
    if (!tex->state.compare_exchange_strong(
            expected, TextureState::Upgrading,
            std::memory_order_acq_rel, std::memory_order_acquire))
    {
        tex->upgrade_queued.store(false, std::memory_order_release);
        return;
    }

    // Hold a ref so ManagedTexture cannot be freed while worker reads mip0_cache
    AddManagedRef(tex);
    in_flight_upgrades_.fetch_add(1, std::memory_order_relaxed);

    const UpgradeRequest req{tex, frame};
    if (!worker_.Requests().try_push(req)) {
        // Ring full: revert cleanly without blocking the render thread
        in_flight_upgrades_.fetch_sub(1, std::memory_order_relaxed);
        tex->state.store(TextureState::Cold_LowMip, std::memory_order_release);
        tex->upgrade_queued.store(false, std::memory_order_release);
        ReleaseManagedRef(tex);
    }
}

// ── Per-frame Present() driver ────────────────────────────────────

void VSTCCore::PollFrameFences() {
    bool any_query = false;
    for (auto& fs : frame_fences_) {
        if (fs.query) any_query = true;
        if (!fs.pending || !fs.query) continue;
        BOOL done = FALSE;
        const HRESULT hr = real_context_->GetData(
            fs.query, &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_OK && done) {
            if (fs.frame > completed_gpu_frame_) {
                completed_gpu_frame_ = fs.frame;
            }
            fs.pending = false;
        }
    }
    if (!any_query) {
        completed_gpu_frame_ = CurrentFrame();
    }
}

void VSTCCore::IssueFrameFence(uint64_t frame) {
    if (!real_context_) return;
    for (auto& fs : frame_fences_) {
        if (fs.query && !fs.pending) {
            fs.frame   = frame;
            fs.pending = true;
            real_context_->End(fs.query);
            return;
        }
    }
}

void VSTCCore::MaybeTickVrFrame() noexcept {
    if (!initialised_ || !settings_.vr_flush_tick || qpc_freq_ == 0)
        return;
    if (activity_.in_present.load(std::memory_order_relaxed) != 0)
        return;

    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    const uint64_t now_qpc = static_cast<uint64_t>(now.QuadPart);

    // Stay completely passive while desktop IDXGISwapChain::Present is actively firing.
    const uint64_t last_real = last_real_present_qpc_.load(std::memory_order_relaxed);
    const uint64_t stall_ticks = (qpc_freq_ * config::kVrPresentStallMs) / 1000ull;
    if (last_real != 0 && now_qpc > last_real && (now_qpc - last_real) < stall_ticks)
        return;

    // Throttle VR fallback ticks to <= kVrFallbackTickHz (60 Hz) even if multiple Flushes occur per eye.
    const uint64_t last_tick = last_present_qpc_.load(std::memory_order_relaxed);
    const uint64_t min_interval = std::max<uint64_t>(1ull, qpc_freq_ / config::kVrFallbackTickHz);
    if (last_tick != 0 && now_qpc > last_tick && (now_qpc - last_tick) < min_interval)
        return;

    if (vr_tick_busy_.test_and_set(std::memory_order_acquire))
        return;
    OnPrePresent(false);
    vr_tick_busy_.clear(std::memory_order_release);
}

void VSTCCore::OnPrePresent(bool from_real_present) {
    if (!initialised_) return;

    struct PresentActivityGuard {
        std::atomic<uint32_t>& ctr;
        explicit PresentActivityGuard(std::atomic<uint32_t>& c) noexcept : ctr(c) {
            ctr.fetch_add(1, std::memory_order_relaxed);
        }
        ~PresentActivityGuard() noexcept {
            ctr.fetch_sub(1, std::memory_order_relaxed);
        }
    } present_guard(activity_.in_present);

    LARGE_INTEGER pre_t0{};
    ::QueryPerformanceCounter(&pre_t0);
    const uint64_t t0_qpc = static_cast<uint64_t>(pre_t0.QuadPart);
    render_tid_.store(::GetCurrentThreadId(), std::memory_order_relaxed);
    last_present_qpc_.store(t0_qpc, std::memory_order_release);
    if (from_real_present) {
        last_real_present_qpc_.store(t0_qpc, std::memory_order_release);
    }

    const uint64_t frame = frame_counter_.fetch_add(1, std::memory_order_relaxed) + 1;

    // 0. Advance non-blocking GPU event-query fence ring before reclaiming resources
    vstc::log::SetLastStage("Present::PollFences", frame);
    PollFrameFences();

    // 1. Check GPU upload duration from previous frame (TDR guardrail)
    vstc::log::SetLastStage("Present::PollUploadTs", frame);
    PollUploadTimestamp();
    const bool tdr_paused = (paused_frames_ > 0);
    if (tdr_paused) {
        --paused_frames_;
    }

    // 2. Reclaim COM objects & retired ManagedTexture entries >= 8 frames old AND GPU completed
    vstc::log::SetLastStage("Present::DeferredTick", frame);
    if (TryEnterExclusiveDeferred()) {
        deferred_.Tick(frame, completed_gpu_frame_);
        registry_.TickDeferredDeletes(frame);
        ExitExclusiveDeferred();
    }

    // 3. Enforce double-watermark VRAM budget (82% -> 72%) + 20-frame/500ms cooldown
    vstc::log::SetLastStage("Present::LruEvict", frame);
    const uint64_t now_ms = ::GetTickCount64();
    const uint32_t evicted_now = lru_.RunEviction(vram_, registry_, deferred_, frame, now_ms);
    total_evictions_ += evicted_now;

    {
        const VRAMInfo post_vram = vram_.Query();
        last_vram_fraction_.store(static_cast<double>(post_vram.usage_fraction), std::memory_order_release);
        if (post_vram.budget_bytes > 0) {
            const uint64_t pending   = deferred_.PendingBytes();
            const uint64_t projected = (post_vram.usage_bytes > pending)
                ? (post_vram.usage_bytes - pending) : 0;
            const double frac = static_cast<double>(projected)
                / static_cast<double>(post_vram.budget_bytes);

            lru_cooldown_active_ = lru_.IsPressureLocked();
            const bool pause = lru_cooldown_active_ ||
                tdr_paused ||
                (frac >= static_cast<double>(settings_.vram_pause_watermark));
            upgrade_paused_.store(pause, std::memory_order_release);

            const bool no_pending_work =
                !active_slice_.active &&
                in_flight_upgrades_.load(std::memory_order_acquire) == 0 &&
                pending_results_.empty();
            const uint64_t dx12_idle_frames = (!UseNoDx12() && dx12_backend_.IsReady())
                ? dx12_backend_.IdleFrames(frame)
                : 0ull;
            const bool trim_dx12_pool =
                !UseNoDx12() &&
                dx12_backend_.PoolAllocatedBytes() > 0 &&
                no_pending_work &&
                (lru_cooldown_active_ ||
                 frac >= static_cast<double>(settings_.vram_high_watermark) ||
                 dx12_idle_frames >= config::kDx12IdleTrimFrames);
            const bool trim_staging =
                no_pending_work &&
                (frac >= 0.92 || lru_cooldown_active_);

            if (trim_staging || trim_dx12_pool) {
                vstc::log::SetLastStage("Present::TrimPools", frame);
                const uint32_t freed_stg = trim_staging
                    ? staging_.Trim(frame, completed_gpu_frame_, deferred_)
                    : 0u;
                const uint32_t dx12_before = dx12_backend_.PoolAllocatedBytes();
                const bool freed_dx12 = trim_dx12_pool && dx12_backend_.ReleasePoolIfIdle();
                if (freed_stg > 0 || freed_dx12) {
                    VSTC_LOG("VRAM", "Trimmed pools (VRAM=%.1f%% Idle=%lluf Staging=%.1fMB DX12=%.1fMB)",
                             frac * 100.0,
                             dx12_idle_frames,
                             static_cast<double>(freed_stg) / (1024.0 * 1024.0),
                             freed_dx12 ? (static_cast<double>(dx12_before) / (1024.0 * 1024.0)) : 0.0);
                }
            }
        }
    }

    // 4. Prune stale staging shadows + poll F9 dumper hotkey & capture max 1 resident texture/frame
    if ((frame & 63u) == 0 && frame > 120u) {
        shadow_.PruneOlderThan(frame - 120u);
        srv_map_.CompactIfNeeded();
    }
    PollDumperHotkeysAndCapture(frame);

    // 5. Drain completed worker upgrades (budget-limited)
    vstc::log::SetLastStage("Present::DrainUpgrades", frame);
    DrainCompletedUpgrades(frame, tdr_paused);

    // 5b. Harvest deferred-context cold hits on render thread (single SPSC producer)
    if (has_deferred_hints_.exchange(false, std::memory_order_acq_rel)) {
        vstc::log::SetLastStage("Present::DeferredHints", frame);
        const bool paused = upgrade_paused_.load(std::memory_order_acquire);
        const double raw_vram_frac = last_vram_fraction_.load(std::memory_order_relaxed);
        registry_.ForEach([&](ManagedTexture* tex) {
            if (!tex->want_upgrade.exchange(false, std::memory_order_acq_rel))
                return;
            if (!paused &&
                in_flight_upgrades_.load(std::memory_order_acquire) < config::kPinnedSlotCount &&
                tex->state.load(std::memory_order_acquire) == TextureState::Cold_LowMip &&
                tex->CanPromote() &&
                lru_.CanPromoteAfterCooldown(tex, frame, now_ms, raw_vram_frac))
            {
                TryEnqueueUpgrade(tex, frame);
            }
        });
    }

    // 6. Wake worker thread once per frame if any requests were queued
    if (!worker_.Requests().empty()) {
        worker_.NotifyWork();
    }

    // 6b. Mark end-of-frame GPU fence & accumulate proxy CPU overhead
    vstc::log::SetLastStage("Present::IssueFence", frame);
    IssueFrameFence(frame);
    LARGE_INTEGER pre_t1{};
    ::QueryPerformanceCounter(&pre_t1);
    accum_pre_present_qpc_ += static_cast<uint64_t>(std::max<LONGLONG>(0, pre_t1.QuadPart - pre_t0.QuadPart));

    // 7. Periodic telemetry output
    LogTelemetryIfDue(frame);
    vstc::log::SetLastStage("Idle", frame);
}

void VSTCCore::PollUploadTimestamp() {
    if (!gpu_ts_pending_ || !gpu_ts_disjoint_ || !gpu_ts_begin_ || !gpu_ts_end_)
        return;

    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
    const HRESULT hr_d = real_context_->GetData(
        gpu_ts_disjoint_, &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr_d == S_FALSE)
        return;  // GPU still executing that frame

    gpu_ts_pending_ = false;
    if (hr_d != S_OK || disjoint.Disjoint || disjoint.Frequency == 0)
        return;

    UINT64 t0 = 0, t1 = 0;
    if (real_context_->GetData(gpu_ts_begin_, &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
        real_context_->GetData(gpu_ts_end_,   &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
        t1 >= t0)
    {
        last_upload_ms_ = static_cast<float>(
            static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(disjoint.Frequency));
        if (last_upload_ms_ > settings_.gpu_budget_ms) {
            const uint32_t cooldown = ComputeTdrCooldownFrames(last_upload_ms_, settings_.gpu_budget_ms);
            paused_frames_ = std::max(paused_frames_, cooldown);
            VSTC_WARN("TDR", "Upload GPU time %.2f ms > %.2f ms guardrail -> pausing %u frames",
                      last_upload_ms_, settings_.gpu_budget_ms, cooldown);
        }
    }
}

bool VSTCCore::CaptureTextureForDump(ManagedTexture* tex) {
    if (!tex || tex->fingerprint == 0 || !real_device_ || !real_context_)
        return false;

    const auto& orig = tex->original_desc;
    const uint64_t total_chain = bcn::TotalMipChainSize(orig.Format, orig.Width, orig.Height, orig.MipLevels);
    if (total_chain == 0) return false;

    DumpJob job{};
    job.fingerprint = tex->fingerprint;
    job.desc        = orig;
    job.hit_count   = tex->hit_count.load(std::memory_order_relaxed);

    if (auto* tf = tex->tex_full.load(std::memory_order_acquire)) {
        job.full_mip_chain.reserve(static_cast<std::size_t>(total_chain));
        for (UINT m = 0; m < orig.MipLevels; ++m) {
            const uint32_t mw = bcn::MipWidth(orig.Width, m);
            const uint32_t mh = bcn::MipHeight(orig.Height, m);
            std::vector<uint8_t> buf;
            uint32_t pitch = 0;
            if (!shadow_.ReadbackFallback(real_device_, real_context_, tf, m, nullptr,
                                          orig.Format, mw, mh, buf, pitch))
            {
                return false;
            }
            job.full_mip_chain.insert(job.full_mip_chain.end(), buf.begin(), buf.end());
        }
    } else if (tex->mip0_ready.load(std::memory_order_acquire) && tex->tex_low) {
        {
            std::lock_guard lock(tex->mip0_mutex);
            if (tex->mip0_cache.data.empty()) return false;
            job.lz4_mip0_data         = tex->mip0_cache.data;
            job.lz4_mip0_uncompressed = tex->mip0_cache.uncompressed_size;
        }
        const uint32_t mip0_bytes = bcn::SliceSize(orig.Format, orig.Width, orig.Height);
        if (total_chain > mip0_bytes) {
            job.low_mip_chain.reserve(static_cast<std::size_t>(total_chain - mip0_bytes));
            for (UINT m = 1; m < orig.MipLevels; ++m) {
                const uint32_t mw = bcn::MipWidth(orig.Width, m);
                const uint32_t mh = bcn::MipHeight(orig.Height, m);
                std::vector<uint8_t> buf;
                uint32_t pitch = 0;
                if (!shadow_.ReadbackFallback(real_device_, real_context_, tex->tex_low, m - 1u, nullptr,
                                              orig.Format, mw, mh, buf, pitch))
                {
                    return false;
                }
                job.low_mip_chain.insert(job.low_mip_chain.end(), buf.begin(), buf.end());
            }
        }
    } else {
        return false;
    }

    if (dumper_.TryEnqueue(std::move(job))) {
        tex->dumped_to_disk.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

void VSTCCore::PollDumperHotkeysAndCapture(uint64_t frame) {
    const bool f9_down = (::GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (f9_down && !prev_f9_down_) {
        dumper_.ToggleEnabled();
    }
    prev_f9_down_ = f9_down;

    if (!dumper_.IsEnabled())
        return;

    if ((frame & 31u) == 0) {
        std::vector<std::pair<uint64_t, uint64_t>> hits;
        registry_.ForEach([&](ManagedTexture* tex) {
            const uint64_t c = tex->hit_count.load(std::memory_order_relaxed);
            if (tex->fingerprint != 0 && c > 0) {
                hits.emplace_back(tex->fingerprint, c);
            }
        });
        dumper_.TrySyncHitCounts(hits);
    }

    // Capture at most 1 already-resident un-dumped texture per Present() to keep frame time smooth.
    ManagedTexture* candidate = nullptr;
    registry_.ForEach([&](ManagedTexture* tex) {
        if (candidate) return;
        if (tex->fingerprint != 0 &&
            !tex->dumped_to_disk.load(std::memory_order_relaxed) &&
            (tex->tex_full.load(std::memory_order_relaxed) != nullptr ||
             tex->mip0_ready.load(std::memory_order_relaxed)) &&
            !dumper_.ShouldSkipCapture(tex->fingerprint))
        {
            candidate = tex;
        }
    });
    if (candidate) {
        CaptureTextureForDump(candidate);
    }
}

void VSTCCore::DrainCompletedUpgrades(uint64_t frame, bool tdr_paused) {
    // Always drain SPSC ring into render-thread deque so the worker never stalls
    bool codec_over_budget = false;
    UpgradeResult popped{};
    while (worker_.Results().try_pop(popped)) {
        in_flight_upgrades_.fetch_sub(1, std::memory_order_relaxed);
        if (popped.success) {
            const float tdr_ms = (popped.max_gpu_submit_ms > 0.0f) ? popped.max_gpu_submit_ms : popped.gpu_codec_ms;
            if (tdr_ms > settings_.gpu_budget_ms) {
                const uint32_t cooldown = ComputeTdrCooldownFrames(tdr_ms, settings_.gpu_budget_ms);
                paused_frames_ = std::max(paused_frames_, cooldown);
                codec_over_budget = true;
                VSTC_WARN("TDR", "GPU codec submit %.2f ms (total=%.2f ms) > %.2f ms guardrail -> pausing %u frames",
                          tdr_ms, popped.gpu_codec_ms, settings_.gpu_budget_ms, cooldown);
            }
        }
        pending_results_.push_back(popped);
    }
    if (codec_over_budget) {
        upgrade_paused_.store(true, std::memory_order_release);
    }

    if (tdr_paused || codec_over_budget || (pending_results_.empty() && !active_slice_.active))
        return;

    // Do not upload new full textures while already above high VRAM watermark or cooling down
    const VRAMInfo vram_info = vram_.Query();
    const uint64_t pending = deferred_.PendingBytes();
    const uint64_t projected = (vram_info.usage_bytes > pending)
        ? (vram_info.usage_bytes - pending) : 0;
    const uint64_t high_bytes = static_cast<uint64_t>(
        static_cast<double>(vram_info.budget_bytes) * settings_.vram_high_watermark);
    const uint64_t low_bytes = static_cast<uint64_t>(
        static_cast<double>(vram_info.budget_bytes) * settings_.vram_low_watermark);
    const bool vram_tight = lru_.IsPressureLocked() ||
        (vram_info.budget_bytes > 0 && projected >= high_bytes);
    const uint32_t max_uploads_this_frame =
        (vram_info.budget_bytes > 0 && projected >= low_bytes) ? 1u : config::kMaxUploadCountPerFrame;

    auto retire_cancelled = [&](UpgradeResult& item) {
        for (uint32_t i = 0; i < item.view_count; ++i) {
            if (item.srv_fulls[i]) deferred_.Enqueue(item.srv_fulls[i], frame);
        }
        if (item.tex_full) {
            const uint64_t fb = item.texture
                ? bcn::TotalMipChainSize(item.texture->original_desc.Format,
                                         item.texture->original_desc.Width,
                                         item.texture->original_desc.Height,
                                         item.texture->original_desc.MipLevels)
                : 0ull;
            deferred_.Enqueue(item.tex_full, frame, fb);
        }
        if (item.pinned_slot) {
            pinned_.Release(item.pinned_slot);
            item.pinned_slot = nullptr;
        }
        if (item.heap_mip0) {
            delete[] item.heap_mip0;
            item.heap_mip0 = nullptr;
            item.heap_mip0_bytes = 0;
        }
        if (item.texture) {
            TextureState expected = TextureState::Upgrading;
            item.texture->state.compare_exchange_strong(expected, TextureState::Cold_LowMip,
                                                       std::memory_order_acq_rel);
            item.texture->upgrade_queued.store(false, std::memory_order_release);
            ReleaseManagedRef(item.texture);
        }
    };

    uint32_t count_used = 0;
    uint32_t bytes_used = 0;
    bool     ts_started = false;

    auto ensure_ts_started = [&]() {
        if (!ts_started && !gpu_ts_pending_ && gpu_ts_disjoint_ && gpu_ts_begin_ && gpu_ts_end_) {
            real_context_->Begin(gpu_ts_disjoint_);
            real_context_->End(gpu_ts_begin_);
            ts_started = true;
        }
    };

    // Resume an in-progress large-texture slice upload before starting new items
    if (active_slice_.active) {
        ManagedTexture* tex = active_slice_.res.texture;
        if (!tex || tex->ref_count.load(std::memory_order_acquire) <= 1 ||
            tex->state.load(std::memory_order_acquire) != TextureState::Upgrading || vram_tight)
        {
            retire_cancelled(active_slice_.res);
            active_slice_ = {};
        } else {
            ensure_ts_started();
            if (!AdvanceSliceUpload(frame, bytes_used)) {
                if (ts_started) {
                    real_context_->End(gpu_ts_end_);
                    real_context_->End(gpu_ts_disjoint_);
                    gpu_ts_pending_ = true;
                }
                return;
            }
            ++count_used;
            ++total_upgrades_;
        }
    }

    while (!pending_results_.empty() && !active_slice_.active) {
        UpgradeResult& front = pending_results_.front();
        ManagedTexture* tex = front.texture;

        const bool cancelled =
            !front.success || !tex ||
            tex->ref_count.load(std::memory_order_acquire) <= 1 ||
            tex->state.load(std::memory_order_acquire) != TextureState::Upgrading ||
            vram_tight;

        if (cancelled) {
            retire_cancelled(front);
            pending_results_.pop_front();
            continue;
        }

        const uint32_t mip0_bytes = (front.mip0_bytes > 0)
            ? front.mip0_bytes
            : bcn::SliceSize(tex->original_desc.Format, tex->original_desc.Width, tex->original_desc.Height);
        const uint32_t budget_cost = front.used_channel_a ? (mip0_bytes / 3u) : mip0_bytes;
        const bool over_budget = (count_used >= max_uploads_this_frame) ||
                                 (count_used > 0 && (bytes_used + budget_cost > settings_.frame_budget_bytes));
        if (over_budget)
            break;

        ensure_ts_started();

        // If Channel B Mip 0 exceeds per-frame byte budget or uses >16MB heap staging (8K mips=1), stream in slices
        if (!front.used_channel_a &&
            (mip0_bytes > settings_.frame_budget_bytes || front.heap_mip0 != nullptr) &&
            (front.pinned_slot || front.heap_mip0))
        {
            active_slice_.res           = front;
            active_slice_.next_block_y  = 0;
            active_slice_.total_block_y = bcn::BlockCountY(tex->original_desc.Height);
            active_slice_.compact_pitch = bcn::RowPitch(tex->original_desc.Format, tex->original_desc.Width);
            active_slice_.active        = true;
            pending_results_.pop_front();

            if (!AdvanceSliceUpload(frame, bytes_used)) {
                break; // Remaining slices continue on next frame
            }
            ++count_used;
            ++total_upgrades_;
            continue;
        }

        if (!UploadSingleUpgrade(front, frame, bytes_used)) {
            break;
        }

        ++count_used;
        ++total_upgrades_;
        pending_results_.pop_front();
    }

    if (ts_started) {
        real_context_->End(gpu_ts_end_);
        real_context_->End(gpu_ts_disjoint_);
        gpu_ts_pending_ = true;
    }
}

bool VSTCCore::AdvanceSliceUpload(uint64_t frame, uint32_t& bytes_uploaded) {
    if (!active_slice_.active) return true;
    const UpgradeResult& res = active_slice_.res;
    ManagedTexture* tex = res.texture;
    const auto& orig = tex->original_desc;

    const uint32_t budget_avail = (settings_.frame_budget_bytes > bytes_uploaded)
        ? (settings_.frame_budget_bytes - bytes_uploaded)
        : 0u;
    if (bytes_uploaded > 0 && budget_avail < active_slice_.compact_pitch)
        return false;

    const uint32_t max_rows_staging = std::max(1u, config::kPinnedSlotBytes / active_slice_.compact_pitch);
    const uint32_t max_rows_this_frame = std::max(
        1u,
        std::min({active_slice_.total_block_y - active_slice_.next_block_y,
                  std::max(1u, budget_avail / active_slice_.compact_pitch),
                  max_rows_staging}));
    const uint32_t slice_h = max_rows_this_frame * 4u;

    StagingPool::Slot* staging_slot = staging_.AcquireForRenderThread(
        orig.Format, orig.Width, std::min(orig.Height, slice_h),
        frame, completed_gpu_frame_, deferred_);
    if (!staging_slot)
        return false;

    const uint8_t* src_base = res.heap_mip0
        ? res.heap_mip0
        : (res.pinned_slot ? res.pinned_slot->data : nullptr);
    if (!src_base)
        return false;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(real_context_->Map(staging_slot->tex, 0, D3D11_MAP_WRITE, 0, &mapped)))
        return false;

    const uint8_t* src_ptr = src_base +
        static_cast<std::size_t>(active_slice_.next_block_y) * active_slice_.compact_pitch;
    auto* dst_ptr = static_cast<uint8_t*>(mapped.pData);
    for (uint32_t r = 0; r < max_rows_this_frame; ++r) {
        std::memcpy(dst_ptr + static_cast<std::size_t>(r) * mapped.RowPitch,
                    src_ptr + static_cast<std::size_t>(r) * active_slice_.compact_pitch,
                    active_slice_.compact_pitch);
    }
    real_context_->Unmap(staging_slot->tex, 0);

    const UINT dst_y = active_slice_.next_block_y * 4u;
    const UINT copy_h = std::min(orig.Height - dst_y, slice_h);
    D3D11_BOX src_box{0u, 0u, 0u, orig.Width, copy_h, 1u};
    real_context_->CopySubresourceRegion(
        res.tex_full, 0, 0u, dst_y, 0u, staging_slot->tex, 0, &src_box);
    staging_.MarkSubmitted(staging_slot, frame);

    bytes_uploaded += max_rows_this_frame * active_slice_.compact_pitch;
    active_slice_.next_block_y += max_rows_this_frame;
    if (active_slice_.next_block_y < active_slice_.total_block_y)
        return false;  // Keep active_slice_ open for next frame!

    // Final slice done -> copy Mip 1..N-1 (for stripped multi-mip textures) + swap SRVs atomically
    if (!tex->is_downsampled_mip1) {
        for (UINT m = 1; m < orig.MipLevels; ++m) {
            real_context_->CopySubresourceRegion(
                res.tex_full, m, 0, 0, 0, tex->tex_low, m - 1, nullptr);
        }
    }
    const float clamped_lod = tex->min_lod.load(std::memory_order_relaxed);
    if (clamped_lod > 0.0f) {
        real_context_->SetResourceMinLOD(res.tex_full, clamped_lod);
    }
    if (active_slice_.res.pinned_slot) {
        pinned_.Release(active_slice_.res.pinned_slot);
        active_slice_.res.pinned_slot = nullptr;
    }
    if (active_slice_.res.heap_mip0) {
        delete[] active_slice_.res.heap_mip0;
        active_slice_.res.heap_mip0 = nullptr;
        active_slice_.res.heap_mip0_bytes = 0;
    }

    {
        std::lock_guard lock(tex->srv_mutex);
        for (uint32_t i = 0; i < res.view_count; ++i) {
            SRVBinding* b = res.bindings[i];
            if (b && res.srv_fulls[i]) {
                b->srv_full.store(res.srv_fulls[i], std::memory_order_release);
                b->active_srv.store(res.srv_fulls[i], std::memory_order_release);
            }
        }
    }

    const uint32_t tex_id = tex->id;
    tex->tex_full.store(res.tex_full, std::memory_order_release);
    tex->state.store(TextureState::Hot_FullMip, std::memory_order_release);
    tex->upgrade_queued.store(false, std::memory_order_release);
    ReleaseManagedRef(tex);
    active_slice_ = {};

    VSTC_LOG("Upload", "Promoted tex id=%u (%ux%u, sliced Channel B) to Hot_FullMip",
             tex_id, orig.Width, orig.Height);
    return true;
}

bool VSTCCore::UploadSingleUpgrade(UpgradeResult& res, uint64_t frame, uint32_t& bytes_uploaded) {
    ManagedTexture* tex = res.texture;
    const auto& orig = tex->original_desc;
    const uint32_t mip0_bytes = (res.mip0_bytes > 0)
        ? res.mip0_bytes
        : bcn::SliceSize(orig.Format, orig.Width, orig.Height);

    if (res.used_channel_a) {
        // Channel A: DX12 Compute already populated Mip 0 directly via SHARED_NTHANDLE.
        // GPU-wait on the shared fence before DX11 touches tex_full.
        if (real_context4_ && dx12_backend_.SharedDX11Fence()) {
            real_context4_->Wait(dx12_backend_.SharedDX11Fence(), res.dx12_fence_val);
        }
        if (!tex->is_downsampled_mip1) {
            for (UINT m = 1; m < orig.MipLevels; ++m) {
                real_context_->CopySubresourceRegion(
                    res.tex_full, m, 0, 0, 0, tex->tex_low, m - 1, nullptr);
            }
        }
        const float clamped_lod = tex->min_lod.load(std::memory_order_relaxed);
        if (clamped_lod > 0.0f) {
            real_context_->SetResourceMinLOD(res.tex_full, clamped_lod);
        }
        bytes_uploaded += static_cast<uint32_t>(mip0_bytes / 3u);
    } else {
        const uint8_t* src_ptr = res.heap_mip0
            ? res.heap_mip0
            : (res.pinned_slot ? res.pinned_slot->data : nullptr);
        if (!src_ptr)
            return false;

        StagingPool::Slot* staging_slot = staging_.AcquireForRenderThread(
            orig.Format, orig.Width, orig.Height, frame, completed_gpu_frame_, deferred_);
        if (!staging_slot)
            return false;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = real_context_->Map(staging_slot->tex, 0, D3D11_MAP_WRITE, 0, &mapped);
        if (FAILED(hr)) {
            VSTC_WARN("Upload", "Staging Map failed (hr=0x%08x) for tex id=%u", hr, tex->id);
            return false;
        }

        const uint32_t block_rows    = bcn::BlockCountY(orig.Height);
        const uint32_t compact_pitch = bcn::RowPitch(orig.Format, orig.Width);
        auto*          dst_ptr       = static_cast<uint8_t*>(mapped.pData);

        for (uint32_t r = 0; r < block_rows; ++r) {
            std::memcpy(dst_ptr + static_cast<std::size_t>(r) * mapped.RowPitch,
                        src_ptr + static_cast<std::size_t>(r) * compact_pitch,
                        compact_pitch);
        }
        real_context_->Unmap(staging_slot->tex, 0);

        D3D11_BOX src_box{0, 0, 0, orig.Width, orig.Height, 1};
        real_context_->CopySubresourceRegion(
            res.tex_full, 0, 0, 0, 0, staging_slot->tex, 0, &src_box);

        if (!tex->is_downsampled_mip1) {
            for (UINT m = 1; m < orig.MipLevels; ++m) {
                real_context_->CopySubresourceRegion(
                    res.tex_full, m, 0, 0, 0, tex->tex_low, m - 1, nullptr);
            }
        }

        const float clamped_lod = tex->min_lod.load(std::memory_order_relaxed);
        if (clamped_lod > 0.0f) {
            real_context_->SetResourceMinLOD(res.tex_full, clamped_lod);
        }

        staging_.MarkSubmitted(staging_slot, frame);
        if (res.pinned_slot) {
            pinned_.Release(res.pinned_slot);
            res.pinned_slot = nullptr;
        }
        if (res.heap_mip0) {
            delete[] res.heap_mip0;
            res.heap_mip0 = nullptr;
            res.heap_mip0_bytes = 0;
        }
        bytes_uploaded += mip0_bytes;
    }

    // Atomically swap active SRV pointers for every registered view
    {
        std::lock_guard lock(tex->srv_mutex);
        for (uint32_t i = 0; i < res.view_count; ++i) {
            SRVBinding* b = res.bindings[i];
            if (b && res.srv_fulls[i]) {
                b->srv_full.store(res.srv_fulls[i], std::memory_order_release);
                b->active_srv.store(res.srv_fulls[i], std::memory_order_release);
            }
        }
    }

    const uint32_t tex_id = tex->id;
    tex->tex_full.store(res.tex_full, std::memory_order_release);
    tex->state.store(TextureState::Hot_FullMip, std::memory_order_release);
    tex->upgrade_queued.store(false, std::memory_order_release);

    ReleaseManagedRef(tex);

    VSTC_LOG("Upload", "Promoted tex id=%u (%ux%u, %s) to Hot_FullMip",
             tex_id, orig.Width, orig.Height, res.used_channel_a ? "ChA" : "ChB");
    return true;
}

void VSTCCore::LogTelemetryIfDue(uint64_t frame) {
    if (!config::kEnableFileLog && !config::kEnableConsoleLog) return;

    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    const double elapsed_ms =
        static_cast<double>(static_cast<uint64_t>(now.QuadPart) - last_log_qpc_) * 1000.0
        / static_cast<double>(qpc_freq_);
    if (elapsed_ms < static_cast<double>(config::kLogFlushIntervalMs))
        return;

    const uint64_t interval_qpc = static_cast<uint64_t>(now.QuadPart) - last_log_qpc_;
    const uint64_t interval_frames = (frame >= last_log_frame_) ? (frame - last_log_frame_) : 0;
    const double avg_pre_ms = (interval_frames > 0)
        ? (static_cast<double>(accum_pre_present_qpc_) * 1000.0 /
           (static_cast<double>(qpc_freq_) * static_cast<double>(interval_frames)))
        : 0.0;
    const double avg_fps = (interval_qpc > 0)
        ? (static_cast<double>(interval_frames) * static_cast<double>(qpc_freq_) /
           static_cast<double>(interval_qpc))
        : 0.0;

    last_log_qpc_          = static_cast<uint64_t>(now.QuadPart);
    last_log_frame_        = frame;
    accum_pre_present_qpc_ = 0;

    uint32_t cold = 0, upg = 0, hot = 0;
    std::size_t ram_bytes = 0;
    uint64_t vram_saved_bytes = 0;
    registry_.ForEach([&](ManagedTexture* tex) {
        const auto st = tex->state.load(std::memory_order_relaxed);
        switch (st) {
            case TextureState::Cold_LowMip: ++cold; break;
            case TextureState::Upgrading:   ++upg;  break;
            case TextureState::Hot_FullMip: ++hot;  break;
        }
        if (st != TextureState::Hot_FullMip) {
            const uint64_t arr = std::max<uint64_t>(1ull, tex->original_desc.ArraySize);
            const uint64_t full_s = static_cast<uint64_t>(bcn::SliceSize(
                tex->original_desc.Format, tex->original_desc.Width, tex->original_desc.Height)) * arr;
            const uint64_t low_s = tex->is_downsampled_mip1
                ? (static_cast<uint64_t>(bcn::SliceSize(tex->original_desc.Format, tex->low_width, tex->low_height)) * arr)
                : 0ull;
            vram_saved_bytes += (full_s > low_s) ? (full_s - low_s) : 0ull;
        }
        ram_bytes += tex->mip0_compressed_bytes.load(std::memory_order_relaxed);
    });

    const VRAMInfo vi = vram_.Query();
    VSTC_LOG("Telemetry",
             "Frame=%llu FPS=%.1f PreCPU=%.3fms | Backend=%s | Managed=%zu (Cold=%u Upg=%u Hot=%u Lock=%d) | Saved=%.1fMB LZ4=%.1f/%.0fMB DX12Pool=%.0fMB | PakHit=%llu(Gpu=%llu,Cpu=%llu,Lz4=%llu) LZ4Fb=%llu ChA=%llu ChB=%llu CodecGPU=%.2fms CodecCPU=%.2fms Mip1Ds=%llu(%.2fms) | Dump=%u(%.1fMB) | VRAM=%.0f/%.0fMB (%.1f%%) | Up=%llu Evict=%llu | UploadGPU=%.2fms | Def=%zu(GpuF=%llu) | DefCtx=%llu DefHit=%llu | Tex2D[tot=%llu mgd=%llu(mip1=%llu,init=%llu,strm=%llu) skip(sz=%llu,bcn=%llu,mip=%llu,bu=%llu,oth=%llu)]",
             frame, avg_fps, avg_pre_ms,
             BackendName(),
             registry_.Count(), cold, upg, hot, lru_.IsPressureLocked() ? 1 : 0,
             static_cast<double>(vram_saved_bytes) / (1024.0 * 1024.0),
             static_cast<double>(ram_bytes) / (1024.0 * 1024.0),
             static_cast<double>(settings_.lz4_ram_budget_bytes) / (1024.0 * 1024.0),
             UseNoDx12() ? 0.0 : static_cast<double>(dx12_backend_.PoolAllocatedBytes()) / (1024.0 * 1024.0),
             worker_.PakHits(), worker_.PakGpuHits(), worker_.PakCpuHits(), worker_.PakLz4Hits(),
             worker_.Lz4Fallbacks(),
             worker_.ChannelACount(), worker_.ChannelBCount(),
             worker_.LastGpuCodecMs(),
             worker_.LastCpuCodecMs(),
             downsample_count_.load(std::memory_order_relaxed),
             last_downsample_ms_.load(std::memory_order_relaxed),
             dumper_.FilesDumped(),
             static_cast<double>(dumper_.BytesWritten()) / (1024.0 * 1024.0),
             static_cast<double>(vi.usage_bytes) / (1024.0 * 1024.0),
             static_cast<double>(vi.budget_bytes) / (1024.0 * 1024.0),
             vi.usage_fraction * 100.f,
             total_upgrades_, total_evictions_,
             last_upload_ms_, deferred_.PendingCount(), completed_gpu_frame_,
             stats_.deferred_contexts.load(std::memory_order_relaxed),
             stats_.deferred_srv_hits.load(std::memory_order_relaxed),
             stats_.total_tex2d.load(std::memory_order_relaxed),
             stats_.managed.load(std::memory_order_relaxed),
             stats_.managed_mip1.load(std::memory_order_relaxed),
             stats_.managed_initial_data.load(std::memory_order_relaxed),
             stats_.managed_deferred_stream.load(std::memory_order_relaxed),
             stats_.skip_size.load(std::memory_order_relaxed),
             stats_.skip_bcn.load(std::memory_order_relaxed),
             stats_.skip_mips.load(std::memory_order_relaxed),
             stats_.skip_bind_usage.load(std::memory_order_relaxed),
             stats_.skip_other.load(std::memory_order_relaxed));
}

void VSTCCore::StartWatchdog() {
    std::lock_guard lock(watchdog_mutex_);
    if (watchdog_thread_.joinable()) return;
    watchdog_stop_ = false;
    last_present_qpc_.store(0, std::memory_order_relaxed);
    render_tid_.store(0, std::memory_order_relaxed);
    watchdog_thread_ = std::thread([this]() { WatchdogLoop(); });
}

void VSTCCore::StopWatchdog() {
    {
        std::lock_guard lock(watchdog_mutex_);
        watchdog_stop_ = true;
    }
    watchdog_cv_.notify_all();
    if (watchdog_thread_.joinable()) {
        watchdog_thread_.join();
    }
}

void VSTCCore::WatchdogLoop() {
    uint64_t last_reported_frame = 0;
    uint64_t last_report_qpc     = 0;

    for (;;) {
        {
            std::unique_lock lock(watchdog_mutex_);
            watchdog_cv_.wait_for(lock, std::chrono::seconds(1), [this]() { return watchdog_stop_; });
            if (watchdog_stop_) return;
        }

        const uint64_t frame = frame_counter_.load(std::memory_order_relaxed);
        const uint64_t lp    = last_present_qpc_.load(std::memory_order_acquire);
        if (frame == 0 || lp == 0 || qpc_freq_ == 0) continue;

        LARGE_INTEGER now{};
        ::QueryPerformanceCounter(&now);
        const uint64_t now_qpc = static_cast<uint64_t>(now.QuadPart);
        if (now_qpc <= lp) continue;

        const double stalled_s = static_cast<double>(now_qpc - lp) / static_cast<double>(qpc_freq_);
        if (stalled_s < 12.0) {
            last_reported_frame = 0;
            continue;
        }
        if (last_reported_frame == frame &&
            last_report_qpc > 0 &&
            (static_cast<double>(now_qpc - last_report_qpc) / static_cast<double>(qpc_freq_)) < 15.0)
        {
            continue;
        }
        last_reported_frame = frame;
        last_report_qpc     = now_qpc;

        // Sample render thread RIP non-destructively: ONLY Suspend -> GetThreadContext -> Resume
        // with zero user-mode locks held while suspended (resolve module AFTER ResumeThread to
        // avoid deadlocking on the Windows Loader Lock).
        char rip_desc[160] = "unknown";
        const DWORD rtid = render_tid_.load(std::memory_order_relaxed);
        uintptr_t sampled_rip = 0;
        bool got_rip = false;
        if (rtid != 0 && rtid != ::GetCurrentThreadId()) {
            HANDLE hthr = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, rtid);
            if (hthr) {
                if (::SuspendThread(hthr) != static_cast<DWORD>(-1)) {
                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL;
                    if (::GetThreadContext(hthr, &ctx)) {
                        sampled_rip = static_cast<uintptr_t>(ctx.Rip);
                        got_rip = true;
                    }
                    ::ResumeThread(hthr);
                }
                ::CloseHandle(hthr);
            }
        }
        if (got_rip) {
            HMODULE hmod = nullptr;
            if (::GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(sampled_rip), &hmod) && hmod)
            {
                char mod_path[MAX_PATH]{};
                ::GetModuleFileNameA(hmod, mod_path, MAX_PATH);
                const char* base = mod_path;
                for (const char* p = mod_path; *p; ++p) {
                    if (*p == '\\' || *p == '/') base = p + 1;
                }
                const uintptr_t off = sampled_rip - reinterpret_cast<uintptr_t>(hmod);
                std::snprintf(rip_desc, sizeof(rip_desc), "%s+0x%llX",
                              base, static_cast<unsigned long long>(off));
            } else {
                std::snprintf(rip_desc, sizeof(rip_desc), "0x%llX",
                              static_cast<unsigned long long>(sampled_rip));
            }
        }

        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        double ws_mb = 0.0, priv_mb = 0.0;
        if (::K32GetProcessMemoryInfo(::GetCurrentProcess(),
                                      reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                      sizeof(pmc)))
        {
            ws_mb   = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
            priv_mb = static_cast<double>(pmc.PrivateUsage)   / (1024.0 * 1024.0);
        }

        uint64_t stage_frame = 0;
        const char* stage = vstc::log::GetLastStage(&stage_frame);
        VSTC_WARN("Watchdog",
                  "Present stalled %.1fs at Frame=%llu | RenderTID=%lu RenderRIP=%s | Stage=%s(f=%llu) | InProxy[createTex=%u realCreateTex=%u mip1Ds=%u createSrv=%u present=%u] | Managed=%zu Tex2D=%llu | RAM[WS=%.0fMB Commit=%.0fMB] VRAM_frac=%.1f%%",
                  stalled_s,
                  static_cast<unsigned long long>(frame),
                  static_cast<unsigned long>(rtid),
                  rip_desc,
                  stage ? stage : "?",
                  static_cast<unsigned long long>(stage_frame),
                  activity_.in_create_tex.load(std::memory_order_relaxed),
                  activity_.in_real_create_tex.load(std::memory_order_relaxed),
                  activity_.in_mip1_ds.load(std::memory_order_relaxed),
                  activity_.in_create_srv.load(std::memory_order_relaxed),
                  activity_.in_present.load(std::memory_order_relaxed),
                  registry_.Count(),
                  static_cast<unsigned long long>(stats_.total_tex2d.load(std::memory_order_relaxed)),
                  ws_mb, priv_mb,
                  last_vram_fraction_.load(std::memory_order_relaxed) * 100.0);
    }
}

} // namespace vstc
