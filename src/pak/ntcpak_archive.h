#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Zero-Copy Memory-Mapped .ntcpak Reader
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <string>
#include <vector>

#include "pak/ntcpak_format.h"

namespace vstc {

struct NtcPakLookupResult {
    const NtcPakEntry* entry        = nullptr;
    const uint8_t*     payload      = nullptr;
    uint32_t           payload_size = 0;
};

/// Read-only memory-mapped wrapper around an `.ntcpak` archive.
/// Concurrent `Lookup()` calls are completely lock-free once `Mount()` returns.
class NtcPakArchive {
public:
    NtcPakArchive() = default;
    ~NtcPakArchive() { Unmount(); }

    NtcPakArchive(const NtcPakArchive&)            = delete;
    NtcPakArchive& operator=(const NtcPakArchive&) = delete;

    bool Mount(const std::wstring& path, bool map_payloads = true);
    void Unmount();

    [[nodiscard]] bool IsMounted() const noexcept { return mounted_; }
    [[nodiscard]] bool IsPayloadMapped() const noexcept { return view_ != nullptr; }
    [[nodiscard]] uint32_t EntryCount() const noexcept { return entry_count_; }
    [[nodiscard]] uint64_t MappedBytes() const noexcept { return view_ ? file_size_ : 0ull; }
    [[nodiscard]] uint64_t FileBytes() const noexcept { return file_size_; }
    [[nodiscard]] uint64_t IndexBytes() const noexcept { return index_buf_.size(); }
    [[nodiscard]] const std::wstring& Path() const noexcept { return path_; }
    [[nodiscard]] const NtcPakEntry* Entries() const noexcept { return entries_; }

    /// Lock-free O(1) open-addressing lookup over resident `.ntcpak` index.
    [[nodiscard]] bool Lookup(uint64_t fingerprint, NtcPakLookupResult& out) const noexcept;

    /// Retrieve and XXH32-verify compressed payload bytes for `entry`.
    /// Uses zero-copy `view_` when mapped (falling back to unbuffered disk read on XXH32 mismatch),
    /// or stateless OVERLAPPED positional `ReadFile` into `scratch` when `map_payloads == false`
    /// (with automatic `FILE_FLAG_NO_BUFFERING` cache-purge retry if XXH32 mismatches).
    [[nodiscard]] bool ReadPayload(
        const NtcPakEntry&    entry,
        std::vector<uint8_t>& scratch,
        const uint8_t*&       out_ptr) const;

private:
    std::wstring         path_;
    void*                file_handle_    = nullptr;
    void*                mapping_handle_ = nullptr;
    const uint8_t*       view_           = nullptr;
    uint64_t             file_size_      = 0;

    std::vector<uint8_t> index_buf_;
    const NtcPakEntry*   entries_        = nullptr;
    const uint32_t*      hash_slots_     = nullptr;
    uint32_t             entry_count_    = 0;
    uint32_t             slot_mask_      = 0;
    bool                 mounted_        = false;
};

} // namespace vstc
