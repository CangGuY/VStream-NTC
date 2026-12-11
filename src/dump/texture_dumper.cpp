// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Non-blocking Async Texture Dumper Implementation
// ═══════════════════════════════════════════════════════════════════
#include "dump/texture_dumper.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <lz4.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "core/bcn_utils.h"
#include "core/vstc_log.h"
#include "core/vstc_settings.h"
#include "dump/dds_io.h"

namespace vstc {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

} // namespace

bool TextureDumper::Init(const std::wstring& dump_dir, uint64_t quota_bytes, bool start_enabled) {
    Shutdown();

    dump_dir_     = dump_dir;
    quota_bytes_  = (quota_bytes > 0) ? quota_bytes : config::kDefaultDumpQuotaBytes;
    bytes_written_.store(0, std::memory_order_relaxed);
    pending_bytes_.store(0, std::memory_order_relaxed);
    files_dumped_.store(0, std::memory_order_relaxed);
    manifest_dirty_.store(false, std::memory_order_relaxed);
    enabled_.store(start_enabled, std::memory_order_release);

    if (start_enabled) {
        std::error_code ec;
        std::filesystem::create_directories(dump_dir_, ec);
    }

    running_.store(true, std::memory_order_release);
    thread_ = std::thread(&TextureDumper::WorkerLoop, this);

    VSTC_LOG("Dump", "TextureDumper ready (active=%d, quota=%lluMB, dir=%ls)",
             start_enabled ? 1 : 0,
             static_cast<unsigned long long>(quota_bytes_ / (1024ull * 1024ull)),
             dump_dir_.c_str());
    return true;
}

void TextureDumper::Shutdown() {
    if (!running_.exchange(false, std::memory_order_acq_rel))
        return;

    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }

    std::lock_guard lock(queue_mu_);
    while (!queue_.empty()) queue_.pop();
    manifest_index_by_fp_.clear();
    manifest_.clear();
}

void TextureDumper::SetEnabled(bool enabled) noexcept {
    const bool prev = enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (enabled && !prev) {
        std::error_code ec;
        std::filesystem::create_directories(dump_dir_, ec);
        VSTC_LOG("Dump", "Texture dumping ENABLED (dir=%ls, quota=%lluMB)",
                 dump_dir_.c_str(),
                 static_cast<unsigned long long>(quota_bytes_ / (1024ull * 1024ull)));
    } else if (!enabled && prev) {
        RequestManifestFlush();
        VSTC_LOG("Dump", "Texture dumping PAUSED (%u files, %.1f MB)",
                 files_dumped_.load(std::memory_order_relaxed),
                 static_cast<double>(bytes_written_.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
    }
}

bool TextureDumper::ToggleEnabled() noexcept {
    const bool now = !enabled_.load(std::memory_order_acquire);
    SetEnabled(now);
    return now;
}

bool TextureDumper::ShouldSkipCapture(uint64_t fingerprint) const {
    if (!enabled_.load(std::memory_order_acquire) || fingerprint == 0)
        return true;
    if (bytes_written_.load(std::memory_order_relaxed) >= quota_bytes_)
        return true;
    if (pending_bytes_.load(std::memory_order_relaxed) >= config::kMaxPendingDumpBytes)
        return true;

    std::unique_lock lock(queue_mu_, std::try_to_lock);
    if (!lock.owns_lock()) return true;
    return manifest_index_by_fp_.find(fingerprint) != manifest_index_by_fp_.end();
}

bool TextureDumper::TryEnqueue(DumpJob&& job) {
    if (!running_.load(std::memory_order_acquire) || !enabled_.load(std::memory_order_acquire))
        return false;
    if (job.fingerprint == 0)
        return false;

    const uint64_t expected_chain = bcn::TotalMipChainSize(
        job.desc.Format, job.desc.Width, job.desc.Height, job.desc.MipLevels);
    if (expected_chain == 0)
        return false;

    if (bytes_written_.load(std::memory_order_relaxed) + expected_chain > quota_bytes_)
        return false;

    const std::size_t job_bytes = job.full_mip_chain.size() +
                                  job.low_mip_chain.size() +
                                  job.lz4_mip0_data.size();
    if (pending_bytes_.load(std::memory_order_relaxed) + job_bytes > config::kMaxPendingDumpBytes)
        return false;

    std::unique_lock lock(queue_mu_, std::try_to_lock);
    if (!lock.owns_lock())
        return false;

    if (manifest_index_by_fp_.find(job.fingerprint) != manifest_index_by_fp_.end())
        return false;

    // Reserve hash slot immediately so duplicate draws in the same frame skip capture.
    const std::size_t idx = manifest_.size();
    DumpManifestEntry placeholder{};
    placeholder.fingerprint      = job.fingerprint;
    placeholder.desc             = job.desc;
    placeholder.hit_count        = job.hit_count;
    placeholder.mip0_bytes       = bcn::SliceSize(job.desc.Format, job.desc.Width, job.desc.Height);
    placeholder.full_chain_bytes = expected_chain;
    manifest_.push_back(std::move(placeholder));
    manifest_index_by_fp_.emplace(job.fingerprint, idx);

    pending_bytes_.fetch_add(job_bytes, std::memory_order_relaxed);
    queue_.push(std::move(job));
    lock.unlock();

    cv_.notify_one();
    return true;
}

void TextureDumper::TrySyncHitCounts(const std::vector<std::pair<uint64_t, uint64_t>>& hits) {
    if (hits.empty() || !running_.load(std::memory_order_acquire)) return;
    std::unique_lock lock(queue_mu_, std::try_to_lock);
    if (!lock.owns_lock()) return;

    bool changed = false;
    for (const auto& [fp, cnt] : hits) {
        auto it = manifest_index_by_fp_.find(fp);
        if (it == manifest_index_by_fp_.end()) continue;
        if (cnt > manifest_[it->second].hit_count) {
            manifest_[it->second].hit_count = cnt;
            changed = true;
        }
    }
    if (changed) {
        manifest_dirty_.store(true, std::memory_order_release);
    }
}

void TextureDumper::RequestManifestFlush() {
    manifest_dirty_.store(true, std::memory_order_release);
    cv_.notify_one();
}

void TextureDumper::WorkerLoop() {
    ::SetThreadDescription(::GetCurrentThread(), L"VStream-NTC TextureDumper");

    auto last_manifest_flush = std::chrono::steady_clock::now();

    while (running_.load(std::memory_order_acquire)) {
        DumpJob job{};
        bool has_job = false;
        {
            std::unique_lock lock(queue_mu_);
            cv_.wait_for(lock, std::chrono::milliseconds(500), [this] {
                return !running_.load(std::memory_order_acquire) ||
                       !queue_.empty() ||
                       manifest_dirty_.load(std::memory_order_acquire);
            });
            if (!queue_.empty()) {
                job = std::move(queue_.front());
                queue_.pop();
                has_job = true;
            }
        }

        if (has_job) {
            const std::size_t job_bytes = job.full_mip_chain.size() +
                                          job.low_mip_chain.size() +
                                          job.lz4_mip0_data.size();
            ProcessJob(job);
            pending_bytes_.fetch_sub(job_bytes, std::memory_order_relaxed);
        }

        const auto now = std::chrono::steady_clock::now();
        if (manifest_dirty_.load(std::memory_order_acquire) &&
            (now - last_manifest_flush >= std::chrono::seconds(2) || (!has_job && manifest_dirty_.exchange(false))))
        {
            std::lock_guard lock(queue_mu_);
            manifest_dirty_.store(false, std::memory_order_release);
            WriteManifestLocked();
            last_manifest_flush = now;
        }
    }

    // Drain any remaining queued jobs before exiting
    for (;;) {
        DumpJob job{};
        {
            std::lock_guard lock(queue_mu_);
            if (queue_.empty()) break;
            job = std::move(queue_.front());
            queue_.pop();
        }
        const std::size_t job_bytes = job.full_mip_chain.size() +
                                      job.low_mip_chain.size() +
                                      job.lz4_mip0_data.size();
        ProcessJob(job);
        pending_bytes_.fetch_sub(job_bytes, std::memory_order_relaxed);
    }

    std::lock_guard lock(queue_mu_);
    if (!manifest_.empty()) {
        WriteManifestLocked();
    }
}

void TextureDumper::ProcessJob(DumpJob& job) {
    const std::wstring filename = MakeDumpDDSFilename(job.fingerprint, job.desc);
    const std::filesystem::path full_path = std::filesystem::path(dump_dir_) / filename;

    std::error_code ec;
    std::filesystem::create_directories(dump_dir_, ec);

    // Build full mip chain off-thread if job came from LZ4 + tex_low readback
    if (job.full_mip_chain.empty()) {
        const uint32_t mip0_bytes = bcn::SliceSize(job.desc.Format, job.desc.Width, job.desc.Height);
        if (mip0_bytes == 0 || job.lz4_mip0_data.empty() ||
            job.lz4_mip0_uncompressed != mip0_bytes)
        {
            return;
        }
        job.full_mip_chain.resize(mip0_bytes + job.low_mip_chain.size());
        const int dec = ::LZ4_decompress_safe(
            reinterpret_cast<const char*>(job.lz4_mip0_data.data()),
            reinterpret_cast<char*>(job.full_mip_chain.data()),
            static_cast<int>(job.lz4_mip0_data.size()),
            static_cast<int>(mip0_bytes));
        if (dec != static_cast<int>(mip0_bytes)) {
            return;
        }
        if (!job.low_mip_chain.empty()) {
            std::memcpy(job.full_mip_chain.data() + mip0_bytes,
                        job.low_mip_chain.data(),
                        job.low_mip_chain.size());
        }
    }

    if (bytes_written_.load(std::memory_order_relaxed) + job.full_mip_chain.size() + 148 > quota_bytes_) {
        return;
    }

    uint64_t file_bytes = 0;
    if (!WriteDDSFile(full_path.c_str(), job.desc,
                      job.full_mip_chain.data(),
                      static_cast<uint32_t>(job.full_mip_chain.size()),
                      &file_bytes))
    {
        return;
    }

    bytes_written_.fetch_add(file_bytes, std::memory_order_relaxed);
    files_dumped_.fetch_add(1, std::memory_order_relaxed);

    {
        std::lock_guard lock(queue_mu_);
        auto it = manifest_index_by_fp_.find(job.fingerprint);
        if (it != manifest_index_by_fp_.end()) {
            manifest_[it->second].filename = filename;
            if (job.hit_count > manifest_[it->second].hit_count) {
                manifest_[it->second].hit_count = job.hit_count;
            }
        }
    }
    manifest_dirty_.store(true, std::memory_order_release);
}

void TextureDumper::WriteManifestLocked() {
    std::vector<DumpManifestEntry> written;
    written.reserve(manifest_.size());
    uint64_t total_saved = 0;
    for (const auto& e : manifest_) {
        if (e.filename.empty()) continue;
        written.push_back(e);
        total_saved += e.mip0_bytes;
    }
    if (written.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(dump_dir_, ec);

    const std::filesystem::path tmp_path = std::filesystem::path(dump_dir_) / L"dump_manifest.json.tmp";
    const std::filesystem::path dst_path = std::filesystem::path(dump_dir_) / L"dump_manifest.json";

    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return;

    out << "{\n"
        << "  \"version\": 1,\n"
        << "  \"total_textures\": " << written.size() << ",\n"
        << "  \"total_bytes_dumped\": " << bytes_written_.load(std::memory_order_relaxed) << ",\n"
        << "  \"quota_bytes\": " << quota_bytes_ << ",\n"
        << "  \"total_vram_saved_bytes\": " << total_saved << ",\n"
        << "  \"textures\": [\n";

    for (std::size_t i = 0; i < written.size(); ++i) {
        const auto& e = written[i];
        char fp_hex[32]{};
        std::snprintf(fp_hex, sizeof(fp_hex), "%016llx", static_cast<unsigned long long>(e.fingerprint));
        const std::string file_utf8 = WideToUtf8(e.filename);

        out << "    {\n"
            << "      \"fingerprint\": \"" << fp_hex << "\",\n"
            << "      \"file\": \"" << file_utf8 << "\",\n"
            << "      \"width\": " << e.desc.Width << ",\n"
            << "      \"height\": " << e.desc.Height << ",\n"
            << "      \"mip_levels\": " << e.desc.MipLevels << ",\n"
            << "      \"array_size\": " << e.desc.ArraySize << ",\n"
            << "      \"dxgi_format\": " << static_cast<uint32_t>(e.desc.Format) << ",\n"
            << "      \"format_name\": \"" << FormatToString(e.desc.Format) << "\",\n"
            << "      \"hit_count\": " << e.hit_count << ",\n"
            << "      \"mip0_bytes\": " << e.mip0_bytes << ",\n"
            << "      \"full_chain_bytes\": " << e.full_chain_bytes << ",\n"
            << "      \"vram_saved_bytes\": " << e.mip0_bytes << "\n"
            << "    }" << (i + 1 < written.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
    out.flush();
    const bool good = out.good();
    out.close();

    if (good) {
        ::MoveFileExW(tmp_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING);
    } else {
        ::DeleteFileW(tmp_path.c_str());
    }
}

} // namespace vstc
