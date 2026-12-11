#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  .ntcpak Archive Builder & Serializer
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "pak/ntcpak_format.h"

namespace vstc {

struct NtcPakInputItem {
    uint64_t             fingerprint         = 0;
    uint32_t             width               = 0;
    uint32_t             height              = 0;
    uint32_t             dxgi_format         = 0;
    uint16_t             mip_levels          = 1;
    uint16_t             codec_id            = 0;
    uint32_t             codec_flags         = 0;
    uint32_t             unpacked_mip0_bytes = 0;
    uint64_t             hit_count_hint      = 0;
    std::vector<uint8_t> payload;
};

/// Build a deduplicated `.ntcpak` archive sorted by fingerprint with an open-addressing
/// hash table sized at >= 2x entry_count (rounded to power of 2).
bool WriteNtcPakFile(
    const std::wstring&                 out_path,
    ColdCodecId                         default_codec,
    const std::vector<NtcPakInputItem>& items,
    uint64_t*                           out_file_bytes = nullptr);

/// Two-pass streaming `.ntcpak` writer supporting multi-threaded encoding and >4 GB archives
/// with near-zero RAM footprint (keeps only 64-byte entry descriptors in RAM, streams payloads
/// sequentially to disk and patches the header/index table at offset 0 on Finalize).
class StreamingNtcPakWriter {
public:
    StreamingNtcPakWriter() = default;
    ~StreamingNtcPakWriter();

    StreamingNtcPakWriter(const StreamingNtcPakWriter&)            = delete;
    StreamingNtcPakWriter& operator=(const StreamingNtcPakWriter&) = delete;

    bool Begin(const std::wstring& out_path, ColdCodecId default_codec, uint32_t max_entries);

    /// Thread-safe payload append; computes XXH32 and records 64-bit aligned offset.
    bool AppendPayload(
        const NtcPakEntry& entry_template,
        const uint8_t*     payload,
        uint32_t           payload_size);

    bool Finalize(uint64_t* out_file_bytes = nullptr);
    void Abort();

    [[nodiscard]] uint32_t EntryCount() const noexcept;
    [[nodiscard]] uint64_t BytesWritten() const noexcept;

private:
    mutable std::mutex       mutex_;
    std::wstring             out_path_;
    void*                    file_handle_    = nullptr;
    ColdCodecId              default_codec_  = ColdCodecId::None;
    uint32_t                 max_entries_    = 0;
    uint32_t                 hash_slots_     = 0;
    uint64_t                 data_offset_    = 0;
    uint64_t                 cursor_         = 0;
    std::vector<NtcPakEntry> entries_;
};

} // namespace vstc
