#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC-DCS  –  Standalone ZIP32/ZIP64 + RFC-1951 DDS Reader
// ═══════════════════════════════════════════════════════════════════
//
//  DCS World stores the vast majority of aircraft, weapon, and terrain
//  textures as `.dds` files inside `.zip` archives (Store & Deflate).
//  This reader parses ZIP32/ZIP64 central directories, gracefully skips
//  encrypted or Eagle-Dynamics protected archives, and supports prefix
//  extraction (early-stop Inflate) so Pass 1 header checks and Pass 2
//  Mip 0 extraction avoid wasting CPU on trailing mip levels.
//
// ═══════════════════════════════════════════════════════════════════
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vstc {

struct ZipDdsEntry {
    std::string internal_name;
    uint64_t    local_header_offset = 0;
    uint64_t    compressed_size     = 0;
    uint64_t    uncompressed_size   = 0;
    uint16_t    method              = 0; // 0 = Store, 8 = Deflate
    uint16_t    flags               = 0;
};

/// Decompress a raw RFC-1951 Deflate stream (`src`, `src_size`) into `out`,
/// stopping early once `out.size() >= max_output_bytes` (or full stream end).
bool InflateRawDeflatePrefix(
    const uint8_t*        src,
    std::size_t           src_size,
    uint64_t              max_output_bytes,
    std::vector<uint8_t>& out);

/// Enumerate all unencrypted Store/Deflate `.dds` entries in a `.zip` file.
/// Returns false cleanly (without crashing) for malformed or protected archives.
bool ListZipDdsEntries(
    const wchar_t*            zip_path,
    std::vector<ZipDdsEntry>& out_entries,
    uint32_t*                 out_encrypted_skipped = nullptr);

/// Extract up to `max_output_bytes` decompressed bytes from a specific ZIP entry.
bool ExtractZipEntryPrefix(
    const wchar_t*        zip_path,
    const ZipDdsEntry&    entry,
    uint64_t              max_output_bytes,
    std::vector<uint8_t>& out_bytes);

} // namespace vstc
