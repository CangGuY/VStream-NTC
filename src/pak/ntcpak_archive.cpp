// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Zero-Copy Memory-Mapped .ntcpak Reader Implementation
// ═══════════════════════════════════════════════════════════════════
#include "pak/ntcpak_archive.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstring>

namespace vstc {

bool NtcPakArchive::Mount(const std::wstring& path) {
    Unmount();
    if (path.empty()) return false;

    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(file, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(NtcPakHeader))) {
        ::CloseHandle(file);
        return false;
    }

    HANDLE mapping = ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) {
        ::CloseHandle(file);
        return false;
    }

    const void* view = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        ::CloseHandle(mapping);
        ::CloseHandle(file);
        return false;
    }

    file_handle_    = file;
    mapping_handle_ = mapping;
    view_           = static_cast<const uint8_t*>(view);
    file_size_      = static_cast<uint64_t>(sz.QuadPart);
    path_           = path;

    NtcPakHeader hdr{};
    std::memcpy(&hdr, view_, sizeof(hdr));
    if (std::memcmp(hdr.magic, kNtcPakMagic, sizeof(kNtcPakMagic)) != 0 ||
        hdr.version != kNtcPakVersion ||
        hdr.header_size != sizeof(NtcPakHeader) ||
        hdr.total_file_size > file_size_)
    {
        Unmount();
        return false;
    }

    const uint64_t entries_bytes = static_cast<uint64_t>(hdr.entry_count) * sizeof(NtcPakEntry);
    const uint64_t slots_bytes   = static_cast<uint64_t>(hdr.hash_table_slots) * sizeof(uint32_t);
    if (hdr.entry_count > 0) {
        const bool is_pow2 = (hdr.hash_table_slots >= 2u) &&
                             ((hdr.hash_table_slots & (hdr.hash_table_slots - 1u)) == 0);
        if (!is_pow2 ||
            hdr.hash_table_slots <= hdr.entry_count ||
            hdr.entries_offset + entries_bytes > file_size_ ||
            hdr.hash_table_offset + slots_bytes > file_size_)
        {
            Unmount();
            return false;
        }
        entries_    = reinterpret_cast<const NtcPakEntry*>(view_ + hdr.entries_offset);
        hash_slots_ = reinterpret_cast<const uint32_t*>(view_ + hdr.hash_table_offset);
        entry_count_ = hdr.entry_count;
        slot_mask_   = hdr.hash_table_slots - 1u;

        for (uint32_t i = 0; i < entry_count_; ++i) {
            const auto& e = entries_[i];
            if (e.payload_offset < hdr.data_offset ||
                e.payload_offset > file_size_ ||
                static_cast<uint64_t>(e.payload_size) > file_size_ - e.payload_offset)
            {
                Unmount();
                return false;
            }
        }
    }

    return true;
}

void NtcPakArchive::Unmount() {
    if (view_) {
        ::UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (mapping_handle_) {
        ::CloseHandle(static_cast<HANDLE>(mapping_handle_));
        mapping_handle_ = nullptr;
    }
    if (file_handle_) {
        ::CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
    entries_     = nullptr;
    hash_slots_  = nullptr;
    entry_count_ = 0;
    slot_mask_   = 0;
    file_size_   = 0;
    path_.clear();
}

bool NtcPakArchive::Lookup(uint64_t fingerprint, NtcPakLookupResult& out) const noexcept {
    if (!view_ || entry_count_ == 0 || fingerprint == 0 || !hash_slots_ || !entries_) {
        return false;
    }

    uint32_t slot = static_cast<uint32_t>(MixFingerprintSlot(fingerprint)) & slot_mask_;
    for (uint32_t probe = 0; probe <= slot_mask_; ++probe) {
        const uint32_t idx = hash_slots_[slot];
        if (idx == kNtcPakEmptySlot) {
            return false;
        }
        if (idx < entry_count_ && entries_[idx].fingerprint == fingerprint) {
            const NtcPakEntry& e = entries_[idx];
            if (e.payload_offset > file_size_ ||
                static_cast<uint64_t>(e.payload_size) > file_size_ - e.payload_offset)
            {
                return false;
            }
            out.entry        = &e;
            out.payload      = view_ + e.payload_offset;
            out.payload_size = e.payload_size;
            return true;
        }
        slot = (slot + 1u) & slot_mask_;
    }
    return false;
}

} // namespace vstc
