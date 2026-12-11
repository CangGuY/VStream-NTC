// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  .ntcpak Archive Builder & Serializer Implementation
// ═══════════════════════════════════════════════════════════════════
#include "pak/ntcpak_builder.h"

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
#include <unordered_map>

namespace vstc {

namespace {

uint64_t AlignUp64(uint64_t v, uint64_t align) noexcept {
    return (v + (align - 1ull)) & ~(align - 1ull);
}

uint32_t NextPow2(uint32_t v) noexcept {
    uint32_t p = 2u;
    while (p < v) p <<= 1u;
    return p;
}

bool WriteAll(HANDLE h, const void* ptr, uint64_t bytes) noexcept {
    const auto* p = static_cast<const uint8_t*>(ptr);
    uint64_t rem = bytes;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(rem, 64ull * 1024 * 1024));
        DWORD written = 0;
        if (!::WriteFile(h, p, chunk, &written, nullptr) || written == 0)
            return false;
        p += written;
        rem -= written;
    }
    return true;
}

} // namespace

bool WriteNtcPakFile(
    const std::wstring&                 out_path,
    ColdCodecId                         default_codec,
    const std::vector<NtcPakInputItem>& items,
    uint64_t*                           out_file_bytes)
{
    if (out_path.empty()) return false;

    // Deduplicate by fingerprint, keeping the item with highest hit hint / valid payload.
    std::unordered_map<uint64_t, size_t> unique_idx;
    std::vector<const NtcPakInputItem*> dedup;
    dedup.reserve(items.size());
    for (const auto& item : items) {
        if (item.fingerprint == 0 || item.payload.empty()) continue;
        auto it = unique_idx.find(item.fingerprint);
        if (it == unique_idx.end()) {
            unique_idx.emplace(item.fingerprint, dedup.size());
            dedup.push_back(&item);
        } else if (item.hit_count_hint > dedup[it->second]->hit_count_hint) {
            dedup[it->second] = &item;
        }
    }

    std::sort(dedup.begin(), dedup.end(), [](const NtcPakInputItem* a, const NtcPakInputItem* b) {
        return a->fingerprint < b->fingerprint;
    });

    const uint32_t count = static_cast<uint32_t>(dedup.size());
    const uint32_t slots = (count > 0) ? NextPow2(count * 2u) : 0u;

    const uint64_t entries_offset = sizeof(NtcPakHeader);
    const uint64_t hash_offset    = entries_offset + static_cast<uint64_t>(count) * sizeof(NtcPakEntry);
    const uint64_t data_offset    = AlignUp64(hash_offset + static_cast<uint64_t>(slots) * sizeof(uint32_t), kNtcPakPayloadAlign);

    std::vector<NtcPakEntry> entries(count);
    uint64_t cursor = data_offset;
    for (uint32_t i = 0; i < count; ++i) {
        const auto* src = dedup[i];
        auto& e = entries[i];
        e.fingerprint         = src->fingerprint;
        e.payload_offset      = cursor;
        e.payload_size        = static_cast<uint32_t>(src->payload.size());
        e.unpacked_mip0_bytes = src->unpacked_mip0_bytes;
        e.width               = src->width;
        e.height              = src->height;
        e.dxgi_format         = src->dxgi_format;
        e.mip_levels          = src->mip_levels;
        e.codec_id            = src->codec_id;
        e.codec_flags         = src->codec_flags;
        e.payload_xxh32       = ::XXH32(src->payload.data(), src->payload.size(), 0x56535443u);
        e.hit_count_hint      = src->hit_count_hint;
        cursor = AlignUp64(cursor + e.payload_size, kNtcPakPayloadAlign);
    }

    std::vector<uint32_t> hash_table(slots, kNtcPakEmptySlot);
    if (slots > 0) {
        const uint32_t mask = slots - 1u;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t s = static_cast<uint32_t>(MixFingerprintSlot(entries[i].fingerprint)) & mask;
            while (hash_table[s] != kNtcPakEmptySlot) {
                s = (s + 1u) & mask;
            }
            hash_table[s] = i;
        }
    }

    NtcPakHeader hdr{};
    std::memcpy(hdr.magic, kNtcPakMagic, sizeof(kNtcPakMagic));
    hdr.version           = kNtcPakVersion;
    hdr.header_size       = sizeof(NtcPakHeader);
    hdr.entry_count       = count;
    hdr.hash_table_slots  = slots;
    hdr.entries_offset    = entries_offset;
    hdr.hash_table_offset = hash_offset;
    hdr.data_offset       = data_offset;
    hdr.total_file_size   = cursor;
    hdr.default_codec_id  = static_cast<uint16_t>(default_codec);

    HANDLE h = ::CreateFileW(out_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    bool ok = WriteAll(h, &hdr, sizeof(hdr));
    if (ok && count > 0) {
        ok = WriteAll(h, entries.data(), static_cast<uint64_t>(count) * sizeof(NtcPakEntry));
    }
    if (ok && slots > 0) {
        ok = WriteAll(h, hash_table.data(), static_cast<uint64_t>(slots) * sizeof(uint32_t));
    }

    const uint8_t zero_pad[kNtcPakPayloadAlign]{};
    const uint64_t pre_data_pos = hash_offset + static_cast<uint64_t>(slots) * sizeof(uint32_t);
    if (ok && data_offset > pre_data_pos) {
        ok = WriteAll(h, zero_pad, data_offset - pre_data_pos);
    }

    for (uint32_t i = 0; ok && i < count; ++i) {
        const auto& src = *dedup[i];
        ok = WriteAll(h, src.payload.data(), src.payload.size());
        const uint64_t end_pos = entries[i].payload_offset + src.payload.size();
        const uint64_t next_pos = AlignUp64(end_pos, kNtcPakPayloadAlign);
        if (ok && next_pos > end_pos) {
            ok = WriteAll(h, zero_pad, next_pos - end_pos);
        }
    }

    ::CloseHandle(h);
    if (!ok) {
        ::DeleteFileW(out_path.c_str());
        return false;
    }
    if (out_file_bytes) *out_file_bytes = cursor;
    return true;
}

StreamingNtcPakWriter::~StreamingNtcPakWriter() {
    Abort();
}

bool StreamingNtcPakWriter::Begin(
    const std::wstring& out_path,
    ColdCodecId         default_codec,
    uint32_t            max_entries)
{
    Abort();
    if (out_path.empty()) return false;

    const uint32_t slots = (max_entries > 0u) ? NextPow2(max_entries * 2u) : 0u;
    const uint64_t entries_offset = sizeof(NtcPakHeader);
    const uint64_t hash_offset    = entries_offset + static_cast<uint64_t>(max_entries) * sizeof(NtcPakEntry);
    const uint64_t data_offset    = AlignUp64(hash_offset + static_cast<uint64_t>(slots) * sizeof(uint32_t), kNtcPakPayloadAlign);

    HANDLE h = ::CreateFileW(out_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    // Reserve header + entry array + hash slot space with zeros before streaming payloads.
    constexpr uint64_t kChunk = 64ull * 1024ull;
    std::vector<uint8_t> zeros(static_cast<std::size_t>(std::min<uint64_t>(data_offset, kChunk)), 0);
    uint64_t rem = data_offset;
    bool ok = true;
    while (ok && rem > 0) {
        const uint64_t n = std::min<uint64_t>(rem, zeros.size());
        ok = WriteAll(h, zeros.data(), n);
        rem -= n;
    }
    if (!ok) {
        ::CloseHandle(h);
        ::DeleteFileW(out_path.c_str());
        return false;
    }

    std::lock_guard lock(mutex_);
    out_path_      = out_path;
    file_handle_   = h;
    default_codec_ = default_codec;
    max_entries_   = max_entries;
    hash_slots_    = slots;
    data_offset_   = data_offset;
    cursor_        = data_offset;
    entries_.clear();
    entries_.reserve(max_entries);
    return true;
}

bool StreamingNtcPakWriter::AppendPayload(
    const NtcPakEntry& entry_template,
    const uint8_t*     payload,
    uint32_t           payload_size)
{
    if (!payload || payload_size == 0 || entry_template.fingerprint == 0)
        return false;

    // Hash payload before taking writer lock so CPU compression threads never block on XXH32.
    const uint32_t payload_crc = ::XXH32(payload, payload_size, 0x56535443u);

    std::lock_guard lock(mutex_);
    HANDLE h = static_cast<HANDLE>(file_handle_);
    if (!h || entries_.size() >= max_entries_) return false;

    NtcPakEntry e = entry_template;
    e.payload_offset = cursor_;
    e.payload_size   = payload_size;
    e.payload_xxh32  = payload_crc;

    if (!WriteAll(h, payload, payload_size))
        return false;

    const uint64_t end_pos  = cursor_ + payload_size;
    const uint64_t next_pos = AlignUp64(end_pos, kNtcPakPayloadAlign);
    if (next_pos > end_pos) {
        const uint8_t zero_pad[kNtcPakPayloadAlign]{};
        if (!WriteAll(h, zero_pad, next_pos - end_pos))
            return false;
    }

    cursor_ = next_pos;
    entries_.push_back(e);
    return true;
}

bool StreamingNtcPakWriter::Finalize(uint64_t* out_file_bytes) {
    std::lock_guard lock(mutex_);
    HANDLE h = static_cast<HANDLE>(file_handle_);
    if (!h) return false;

    std::sort(entries_.begin(), entries_.end(), [](const NtcPakEntry& a, const NtcPakEntry& b) {
        return a.fingerprint < b.fingerprint;
    });

    const uint32_t count = static_cast<uint32_t>(entries_.size());
    const uint32_t slots = hash_slots_;
    const uint64_t entries_offset = sizeof(NtcPakHeader);
    const uint64_t hash_offset    = entries_offset + static_cast<uint64_t>(count) * sizeof(NtcPakEntry);

    std::vector<uint32_t> hash_table(slots, kNtcPakEmptySlot);
    if (slots > 0) {
        const uint32_t mask = slots - 1u;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t s = static_cast<uint32_t>(MixFingerprintSlot(entries_[i].fingerprint)) & mask;
            while (hash_table[s] != kNtcPakEmptySlot) {
                s = (s + 1u) & mask;
            }
            hash_table[s] = i;
        }
    }

    NtcPakHeader hdr{};
    std::memcpy(hdr.magic, kNtcPakMagic, sizeof(kNtcPakMagic));
    hdr.version           = kNtcPakVersion;
    hdr.header_size       = sizeof(NtcPakHeader);
    hdr.entry_count       = count;
    hdr.hash_table_slots  = slots;
    hdr.entries_offset    = entries_offset;
    hdr.hash_table_offset = hash_offset;
    hdr.data_offset       = data_offset_;
    hdr.total_file_size   = cursor_;
    hdr.default_codec_id  = static_cast<uint16_t>(default_codec_);

    LARGE_INTEGER zero_pos{};
    bool ok = (::SetFilePointerEx(h, zero_pos, nullptr, FILE_BEGIN) != FALSE) &&
              WriteAll(h, &hdr, sizeof(hdr));
    if (ok && count > 0) {
        ok = WriteAll(h, entries_.data(), static_cast<uint64_t>(count) * sizeof(NtcPakEntry));
    }
    if (ok && slots > 0) {
        ok = WriteAll(h, hash_table.data(), static_cast<uint64_t>(slots) * sizeof(uint32_t));
    }

    ::CloseHandle(h);
    file_handle_ = nullptr;
    if (!ok) {
        ::DeleteFileW(out_path_.c_str());
        return false;
    }
    if (out_file_bytes) *out_file_bytes = cursor_;
    return true;
}

void StreamingNtcPakWriter::Abort() {
    std::lock_guard lock(mutex_);
    if (file_handle_) {
        ::CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
        if (!out_path_.empty()) {
            ::DeleteFileW(out_path_.c_str());
        }
    }
    entries_.clear();
}

uint32_t StreamingNtcPakWriter::EntryCount() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<uint32_t>(entries_.size());
}

uint64_t StreamingNtcPakWriter::BytesWritten() const noexcept {
    std::lock_guard lock(mutex_);
    return cursor_;
}

} // namespace vstc
