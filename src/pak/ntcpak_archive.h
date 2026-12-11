#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Zero-Copy Memory-Mapped .ntcpak Reader
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <string>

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

    bool Mount(const std::wstring& path);
    void Unmount();

    [[nodiscard]] bool IsMounted() const noexcept { return view_ != nullptr; }
    [[nodiscard]] uint32_t EntryCount() const noexcept { return entry_count_; }
    [[nodiscard]] uint64_t MappedBytes() const noexcept { return file_size_; }
    [[nodiscard]] const std::wstring& Path() const noexcept { return path_; }
    [[nodiscard]] const NtcPakEntry* Entries() const noexcept { return entries_; }

    /// Lock-free O(1) open-addressing lookup over mapped `.ntcpak` index.
    [[nodiscard]] bool Lookup(uint64_t fingerprint, NtcPakLookupResult& out) const noexcept;

private:
    std::wstring       path_;
    void*              file_handle_    = nullptr;
    void*              mapping_handle_ = nullptr;
    const uint8_t*     view_           = nullptr;
    uint64_t           file_size_      = 0;

    const NtcPakEntry* entries_        = nullptr;
    const uint32_t*    hash_slots_     = nullptr;
    uint32_t           entry_count_    = 0;
    uint32_t           slot_mask_      = 0;
};

} // namespace vstc
