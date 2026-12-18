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
#include <xxhash.h>

#include <algorithm>
#include <cstring>

namespace vstc {

namespace {

bool ReadAtOffset(
    HANDLE    h,
    uint64_t  offset,
    void*     dst,
    uint32_t  bytes,
    uint32_t* out_read = nullptr) noexcept
{
    if (out_read) *out_read = 0;
    if (!h || h == INVALID_HANDLE_VALUE || (!dst && bytes > 0))
        return false;

    auto* out = static_cast<uint8_t*>(dst);
    uint32_t done = 0;
    while (done < bytes) {
        const uint64_t cur_off = offset + done;
        OVERLAPPED ov{};
        ov.Offset     = static_cast<DWORD>(cur_off & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(cur_off >> 32);

        const DWORD chunk = bytes - done;
        DWORD got = 0;
        BOOL ok = ::ReadFile(h, out + done, chunk, &got, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_IO_PENDING) {
                ok = ::GetOverlappedResult(h, &ov, &got, TRUE);
            } else if (err == ERROR_HANDLE_EOF) {
                break;
            }
        }
        if (!ok) {
            if (out_read) *out_read = done;
            return false;
        }
        if (got == 0) {
            break;
        }
        done += got;
    }
    if (out_read) *out_read = done;
    return done == bytes;
}

} // namespace

bool NtcPakArchive::Mount(const std::wstring& path, bool map_payloads) {
    Unmount();
    if (path.empty()) return false;

    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(file, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(NtcPakHeader))) {
        ::CloseHandle(file);
        return false;
    }

    file_handle_ = file;
    file_size_   = static_cast<uint64_t>(sz.QuadPart);
    path_        = path;

    NtcPakHeader hdr{};
    if (!ReadAtOffset(file, 0ull, &hdr, static_cast<uint32_t>(sizeof(hdr))) ||
        std::memcmp(hdr.magic, kNtcPakMagic, sizeof(kNtcPakMagic)) != 0 ||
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
            hdr.entries_offset > file_size_ ||
            hdr.hash_table_offset > file_size_ ||
            entries_bytes > file_size_ - hdr.entries_offset ||
            slots_bytes > file_size_ - hdr.hash_table_offset)
        {
            Unmount();
            return false;
        }

        const uint64_t entries_end = hdr.entries_offset + entries_bytes;
        const uint64_t slots_end   = hdr.hash_table_offset + slots_bytes;
        const uint64_t index_end   = std::max<uint64_t>({sizeof(NtcPakHeader), entries_end, slots_end});
        constexpr uint64_t kMaxIndexBytes = 256ull * 1024ull * 1024ull;
        if (index_end > kMaxIndexBytes) {
            Unmount();
            return false;
        }

        index_buf_.resize(static_cast<std::size_t>(index_end));
        if (!ReadAtOffset(file, 0ull, index_buf_.data(), static_cast<uint32_t>(index_end))) {
            Unmount();
            return false;
        }

        entries_     = reinterpret_cast<const NtcPakEntry*>(index_buf_.data() + hdr.entries_offset);
        hash_slots_  = reinterpret_cast<const uint32_t*>(index_buf_.data() + hdr.hash_table_offset);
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

    if (map_payloads) {
        HANDLE mapping = ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping) {
            Unmount();
            return false;
        }
        const void* view = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
        if (!view) {
            ::CloseHandle(mapping);
            Unmount();
            return false;
        }
        mapping_handle_ = mapping;
        view_           = static_cast<const uint8_t*>(view);
    }

    mounted_ = true;
    return true;
}

void NtcPakArchive::Unmount() {
    mounted_ = false;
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
    std::vector<uint8_t>().swap(index_buf_);
    entries_     = nullptr;
    hash_slots_  = nullptr;
    entry_count_ = 0;
    slot_mask_   = 0;
    file_size_   = 0;
    path_.clear();
}

bool NtcPakArchive::Lookup(uint64_t fingerprint, NtcPakLookupResult& out) const noexcept {
    if (!mounted_ || entry_count_ == 0 || fingerprint == 0 || !hash_slots_ || !entries_) {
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
            out.payload      = view_ ? (view_ + e.payload_offset) : nullptr;
            out.payload_size = e.payload_size;
            return true;
        }
        slot = (slot + 1u) & slot_mask_;
    }
    return false;
}

bool NtcPakArchive::ReadPayload(
    const NtcPakEntry&    entry,
    std::vector<uint8_t>& scratch,
    const uint8_t*&       out_ptr) const
{
    out_ptr = nullptr;
    if (!mounted_ || entry.payload_size == 0 ||
        entry.payload_offset > file_size_ ||
        static_cast<uint64_t>(entry.payload_size) > file_size_ - entry.payload_offset)
    {
        return false;
    }

    auto verify_crc = [&](const uint8_t* p) noexcept -> bool {
        return (entry.payload_xxh32 == 0) ||
               (::XXH32(p, entry.payload_size, 0x56535443u) == entry.payload_xxh32);
    };

    if (view_ != nullptr) {
        const uint8_t* p = view_ + entry.payload_offset;
        if (verify_crc(p)) {
            out_ptr = p;
            return true;
        }
    }

    scratch.resize(entry.payload_size);
    if (file_handle_ != nullptr &&
        ReadAtOffset(static_cast<HANDLE>(file_handle_), entry.payload_offset,
                     scratch.data(), entry.payload_size) &&
        verify_crc(scratch.data()))
    {
        out_ptr = scratch.data();
        return true;
    }

    // Self-healing fallback: bypass/purge poisoned Windows standby cache page via FILE_FLAG_NO_BUFFERING
    if (!path_.empty()) {
        HANDLE unbuf = ::CreateFileW(
            path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
        if (unbuf != INVALID_HANDLE_VALUE) {
            constexpr uint64_t kAlign = 4096ull;
            const uint64_t aligned_off = entry.payload_offset & ~(kAlign - 1ull);
            const std::size_t lead = static_cast<std::size_t>(entry.payload_offset - aligned_off);
            const uint64_t need = static_cast<uint64_t>(lead) + entry.payload_size;
            const uint64_t aligned_len64 = (need + kAlign - 1ull) & ~(kAlign - 1ull);

            if (aligned_len64 <= 0xFFFFFFFFull) {
                void* abuf = ::VirtualAlloc(nullptr, static_cast<SIZE_T>(aligned_len64),
                                            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                if (abuf) {
                    uint32_t got = 0;
                    const bool full_ok = ReadAtOffset(unbuf, aligned_off, abuf,
                                                      static_cast<uint32_t>(aligned_len64), &got);
                    const bool eof_ok = !full_ok && (static_cast<uint64_t>(got) >= need);
                    if (full_ok || eof_ok) {
                        std::memcpy(scratch.data(),
                                    static_cast<const uint8_t*>(abuf) + lead,
                                    entry.payload_size);
                        if (verify_crc(scratch.data())) {
                            ::VirtualFree(abuf, 0, MEM_RELEASE);
                            ::CloseHandle(unbuf);
                            out_ptr = scratch.data();
                            return true;
                        }
                    }
                    ::VirtualFree(abuf, 0, MEM_RELEASE);
                }
            }
            ::CloseHandle(unbuf);
        }
    }

    return false;
}

} // namespace vstc
