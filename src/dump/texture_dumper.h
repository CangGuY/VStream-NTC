#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Non-blocking Async Texture Dumper & Manifest
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <d3d11.h>

namespace vstc {

struct DumpJob {
    uint64_t             fingerprint = 0;
    D3D11_TEXTURE2D_DESC desc{};
    uint64_t             hit_count   = 0;

    // Option A: full compacted Mip 0..N-1 already assembled on caller (InitialData).
    std::vector<uint8_t> full_mip_chain;

    // Option B: readback from tex_low (Mip 1..N-1) + compressed Mip 0 decompressed off-thread.
    std::vector<uint8_t> lz4_mip0_data;
    uint32_t             lz4_mip0_uncompressed = 0;
    std::vector<uint8_t> low_mip_chain;
};

struct DumpManifestEntry {
    uint64_t             fingerprint      = 0;
    std::wstring         filename;
    D3D11_TEXTURE2D_DESC desc{};
    uint64_t             hit_count        = 0;
    uint32_t             mip0_bytes       = 0;
    uint64_t             full_chain_bytes = 0;
};

class TextureDumper {
public:
    bool Init(const std::wstring& dump_dir, uint64_t quota_bytes, bool start_enabled);
    void Shutdown();

    ~TextureDumper() { Shutdown(); }

    void SetEnabled(bool enabled) noexcept;
    bool ToggleEnabled() noexcept;
    [[nodiscard]] bool IsEnabled() const noexcept {
        return enabled_.load(std::memory_order_acquire);
    }

    /// True if fingerprint has already been queued/dumped or disk quota is exhausted.
    bool ShouldSkipCapture(uint64_t fingerprint) const;

    /// Non-blocking enqueue from render/creation thread. Uses try_to_lock on queue_mutex_
    /// so the render thread never stalls on disk serialization or manifest writes.
    bool TryEnqueue(DumpJob&& job);

    /// Update latest shader binding hit counts into manifest without blocking render thread.
    void TrySyncHitCounts(const std::vector<std::pair<uint64_t, uint64_t>>& hits);

    /// Flush latest dump_manifest.json (useful after batch dump or shutdown).
    void RequestManifestFlush();

    [[nodiscard]] uint64_t BytesWritten() const noexcept {
        return bytes_written_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint32_t FilesDumped() const noexcept {
        return files_dumped_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t QuotaBytes() const noexcept { return quota_bytes_; }
    [[nodiscard]] const std::wstring& DumpDir() const noexcept { return dump_dir_; }

private:
    void WorkerLoop();
    void ProcessJob(DumpJob& job);
    void WriteManifestLocked();

    std::wstring                         dump_dir_;
    uint64_t                             quota_bytes_ = 0;
    std::atomic<bool>                    enabled_{false};
    std::atomic<bool>                    running_{false};
    std::atomic<bool>                    manifest_dirty_{false};
    std::atomic<uint64_t>                bytes_written_{0};
    std::atomic<uint64_t>                pending_bytes_{0};
    std::atomic<uint32_t>                files_dumped_{0};

    mutable std::mutex                   queue_mu_;
    std::condition_variable              cv_;
    std::queue<DumpJob>                  queue_;
    std::unordered_map<uint64_t, size_t> manifest_index_by_fp_;
    std::vector<DumpManifestEntry>       manifest_;
    std::thread                          thread_;
};

} // namespace vstc
