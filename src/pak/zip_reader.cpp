// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC-DCS  –  Standalone ZIP32/ZIP64 + RFC-1951 DDS Reader
// ═══════════════════════════════════════════════════════════════════
#include "pak/zip_reader.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>

namespace vstc {

namespace {

inline uint16_t ReadU16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t ReadU32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint64_t ReadU64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

bool ReadFileRange(HANDLE h, uint64_t offset, void* dst, uint64_t bytes) noexcept {
    if (bytes == 0) return true;
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN))
        return false;

    auto* ptr = static_cast<uint8_t*>(dst);
    uint64_t rem = bytes;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(rem, 64ull * 1024 * 1024));
        DWORD got = 0;
        if (!::ReadFile(h, ptr, chunk, &got, nullptr) || got == 0)
            return false;
        ptr += got;
        rem -= got;
    }
    return true;
}

bool EndsWithDdsInsensitive(const char* name, std::size_t len) noexcept {
    if (len < 4) return false;
    return name[len - 4] == '.' &&
           std::tolower(static_cast<unsigned char>(name[len - 3])) == 'd' &&
           std::tolower(static_cast<unsigned char>(name[len - 2])) == 'd' &&
           std::tolower(static_cast<unsigned char>(name[len - 1])) == 's';
}

// ── Fast RFC-1951 Canonical Huffman Table ──────────────────────────
struct HuffTable {
    static constexpr int kMaxBits  = 15;
    static constexpr int kFastBits = 10;
    static constexpr int kFastMask = (1 << kFastBits) - 1;

    // Fast lookup: low 11 bits = symbol, high 5 bits = code length (0 = slow path / invalid)
    std::array<uint16_t, 1 << kFastBits> fast{};
    std::array<uint16_t, kMaxBits + 1>   count{};
    std::array<int32_t,  kMaxBits + 2>   first_code{};
    std::array<int32_t,  kMaxBits + 2>   first_sym{};
    std::array<uint16_t, 320>            symbols{};

    static uint32_t ReverseBits(uint32_t code, int len) noexcept {
        uint32_t rev = 0;
        for (int i = 0; i < len; ++i) {
            rev = (rev << 1) | (code & 1u);
            code >>= 1;
        }
        return rev;
    }

    bool Build(const uint8_t* lengths, int num_syms) noexcept {
        if (num_syms <= 0 || num_syms > 320) return false;
        fast.fill(0);
        count.fill(0);

        int max_len = 0;
        for (int i = 0; i < num_syms; ++i) {
            const uint8_t l = lengths[i];
            if (l > kMaxBits) return false;
            ++count[l];
            if (l > max_len) max_len = l;
        }
        if (max_len == 0) {
            // Empty distance tree is valid when a block has only literals
            return true;
        }
        count[0] = 0; // Do not feed unused-symbol count into canonical code base at bits=1

        // Check over-subscribed tree
        int left = 1;
        for (int bits = 1; bits <= kMaxBits; ++bits) {
            left <<= 1;
            left -= count[bits];
            if (left < 0) return false;
        }

        std::array<int32_t, kMaxBits + 1> offsets{};
        int32_t code = 0;
        int32_t sym_off = 0;
        for (int bits = 1; bits <= kMaxBits; ++bits) {
            code = (code + count[bits - 1]) << 1;
            first_code[bits] = code;
            first_sym[bits]  = sym_off;
            offsets[bits]    = sym_off;
            sym_off += count[bits];
        }
        first_sym[kMaxBits + 1] = sym_off;

        for (int i = 0; i < num_syms; ++i) {
            const uint8_t l = lengths[i];
            if (l != 0) {
                symbols[static_cast<std::size_t>(offsets[l]++)] = static_cast<uint16_t>(i);
            }
        }

        // Populate fast lookup table for all codes <= kFastBits
        for (int bits = 1; bits <= kFastBits; ++bits) {
            const int n = count[bits];
            const int fc = first_code[bits];
            const int fs = first_sym[bits];
            const int step = 1 << bits;
            for (int i = 0; i < n; ++i) {
                const uint32_t rev = ReverseBits(static_cast<uint32_t>(fc + i), bits);
                const uint16_t sym = symbols[static_cast<std::size_t>(fs + i)];
                const uint16_t packed = static_cast<uint16_t>((bits << 11) | (sym & 0x7FFu));
                for (uint32_t fill = rev; fill < (1u << kFastBits); fill += static_cast<uint32_t>(step)) {
                    fast[fill] = packed;
                }
            }
        }
        return true;
    }
};

struct BitReader {
    const uint8_t* ptr   = nullptr;
    const uint8_t* end   = nullptr;
    uint64_t       buf   = 0;
    int            nbits = 0;

    void Refill() noexcept {
        while (nbits <= 56 && ptr < end) {
            buf |= static_cast<uint64_t>(*ptr++) << nbits;
            nbits += 8;
        }
    }

    bool ReadBits(int n, uint32_t& out) noexcept {
        if (n == 0) { out = 0; return true; }
        if (nbits < n) Refill();
        if (nbits < n) return false;
        out = static_cast<uint32_t>(buf & ((1ull << n) - 1ull));
        buf >>= n;
        nbits -= n;
        return true;
    }

    void AlignByte() noexcept {
        const int drop = nbits & 7;
        buf >>= drop;
        nbits -= drop;
    }

    bool DecodeHuff(const HuffTable& t, int& out_sym) noexcept {
        if (nbits < HuffTable::kFastBits) Refill();
        if (nbits > 0) {
            const uint16_t entry = t.fast[static_cast<std::size_t>(buf & HuffTable::kFastMask)];
            const int len = entry >> 11;
            if (len != 0 && len <= nbits) {
                buf >>= len;
                nbits -= len;
                out_sym = static_cast<int>(entry & 0x7FFu);
                return true;
            }
        }

        // Slow bit-by-bit decode for 11..15-bit codes (or near stream end)
        int32_t code = 0;
        for (int len = 1; len <= HuffTable::kMaxBits; ++len) {
            if (nbits == 0) {
                Refill();
                if (nbits == 0) return false;
            }
            code = (code << 1) | static_cast<int32_t>(buf & 1ull);
            buf >>= 1;
            --nbits;
            const int32_t cnt = t.count[static_cast<std::size_t>(len)];
            const int32_t diff = code - t.first_code[static_cast<std::size_t>(len)];
            if (diff >= 0 && diff < cnt) {
                out_sym = static_cast<int>(
                    t.symbols[static_cast<std::size_t>(t.first_sym[static_cast<std::size_t>(len)] + diff)]);
                return true;
            }
        }
        return false;
    }
};

constexpr std::array<uint16_t, 29> kLenBase = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
constexpr std::array<uint8_t, 29> kLenExtra = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
constexpr std::array<uint16_t, 30> kDistBase = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
constexpr std::array<uint8_t, 30> kDistExtra = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
constexpr std::array<uint8_t, 19> kCodeLenOrder = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

} // namespace

bool InflateRawDeflatePrefix(
    const uint8_t*        src,
    std::size_t           src_size,
    uint64_t              max_output_bytes,
    std::vector<uint8_t>& out)
{
    out.clear();
    if (max_output_bytes == 0) return true;
    if (!src || src_size == 0) return false;

    const std::size_t reserve_sz = static_cast<std::size_t>(
        std::min<uint64_t>(max_output_bytes, 64ull * 1024 * 1024));
    out.reserve(reserve_sz);

    BitReader br{src, src + src_size, 0, 0};
    HuffTable lit_table{};
    HuffTable dist_table{};
    HuffTable cl_table{};

    bool bfinal = false;
    while (!bfinal && out.size() < max_output_bytes) {
        uint32_t bf = 0, btype = 0;
        if (!br.ReadBits(1, bf) || !br.ReadBits(2, btype))
            return false;
        bfinal = (bf != 0);

        if (btype == 0) {
            // Uncompressed stored block
            br.AlignByte();
            uint32_t len = 0, nlen = 0;
            if (!br.ReadBits(16, len) || !br.ReadBits(16, nlen))
                return false;
            if ((len ^ 0xFFFFu) != nlen)
                return false;

            // Drain any whole bytes remaining in bit buffer first
            uint32_t remaining = len;
            while (remaining > 0 && br.nbits >= 8) {
                const uint8_t b = static_cast<uint8_t>(br.buf & 0xFFu);
                br.buf >>= 8;
                br.nbits -= 8;
                --remaining;
                if (out.size() < max_output_bytes) {
                    out.push_back(b);
                }
            }
            if (remaining > 0) {
                if (static_cast<std::size_t>(br.end - br.ptr) < remaining)
                    return false;
                const uint64_t need = (out.size() < max_output_bytes) ? (max_output_bytes - out.size()) : 0ull;
                const std::size_t copy_n = static_cast<std::size_t>(std::min<uint64_t>(remaining, need));
                if (copy_n > 0) {
                    const std::size_t old_sz = out.size();
                    out.resize(old_sz + copy_n);
                    std::memcpy(out.data() + old_sz, br.ptr, copy_n);
                }
                br.ptr += remaining;
            }
            if (out.size() >= max_output_bytes)
                return true;
            continue;
        }

        if (btype == 1) {
            std::array<uint8_t, 288> lit_lens{};
            for (int i = 0; i <= 143; ++i)   lit_lens[static_cast<std::size_t>(i)] = 8;
            for (int i = 144; i <= 255; ++i) lit_lens[static_cast<std::size_t>(i)] = 9;
            for (int i = 256; i <= 279; ++i) lit_lens[static_cast<std::size_t>(i)] = 7;
            for (int i = 280; i <= 287; ++i) lit_lens[static_cast<std::size_t>(i)] = 8;
            std::array<uint8_t, 32> dist_lens{};
            dist_lens.fill(5);
            if (!lit_table.Build(lit_lens.data(), 288) ||
                !dist_table.Build(dist_lens.data(), 32))
            {
                return false;
            }
        } else if (btype == 2) {
            uint32_t hlit_r = 0, hdist_r = 0, hclen_r = 0;
            if (!br.ReadBits(5, hlit_r) || !br.ReadBits(5, hdist_r) || !br.ReadBits(4, hclen_r))
                return false;
            const int hlit  = static_cast<int>(hlit_r) + 257;
            const int hdist = static_cast<int>(hdist_r) + 1;
            const int hclen = static_cast<int>(hclen_r) + 4;
            if (hlit > 286 || hdist > 30)
                return false;

            std::array<uint8_t, 19> cl_lens{};
            for (int i = 0; i < hclen; ++i) {
                uint32_t v = 0;
                if (!br.ReadBits(3, v)) return false;
                cl_lens[kCodeLenOrder[static_cast<std::size_t>(i)]] = static_cast<uint8_t>(v);
            }
            if (!cl_table.Build(cl_lens.data(), 19))
                return false;

            const int total_codes = hlit + hdist;
            std::array<uint8_t, 320> all_lens{};
            int idx = 0;
            while (idx < total_codes) {
                int sym = 0;
                if (!br.DecodeHuff(cl_table, sym)) return false;
                if (sym < 16) {
                    all_lens[static_cast<std::size_t>(idx++)] = static_cast<uint8_t>(sym);
                } else if (sym == 16) {
                    if (idx == 0) return false;
                    uint32_t extra = 0;
                    if (!br.ReadBits(2, extra)) return false;
                    const int rep = 3 + static_cast<int>(extra);
                    if (idx + rep > total_codes) return false;
                    const uint8_t prev = all_lens[static_cast<std::size_t>(idx - 1)];
                    for (int r = 0; r < rep; ++r)
                        all_lens[static_cast<std::size_t>(idx++)] = prev;
                } else if (sym == 17) {
                    uint32_t extra = 0;
                    if (!br.ReadBits(3, extra)) return false;
                    const int rep = 3 + static_cast<int>(extra);
                    if (idx + rep > total_codes) return false;
                    for (int r = 0; r < rep; ++r)
                        all_lens[static_cast<std::size_t>(idx++)] = 0;
                } else if (sym == 18) {
                    uint32_t extra = 0;
                    if (!br.ReadBits(7, extra)) return false;
                    const int rep = 11 + static_cast<int>(extra);
                    if (idx + rep > total_codes) return false;
                    for (int r = 0; r < rep; ++r)
                        all_lens[static_cast<std::size_t>(idx++)] = 0;
                } else {
                    return false;
                }
            }

            if (!lit_table.Build(all_lens.data(), hlit) ||
                !dist_table.Build(all_lens.data() + hlit, hdist))
            {
                return false;
            }
        } else {
            return false; // Reserved BTYPE == 3
        }

        // Decode literal / length-distance symbols
        while (out.size() < max_output_bytes) {
            int sym = 0;
            if (!br.DecodeHuff(lit_table, sym))
                return false;
            if (sym < 256) {
                out.push_back(static_cast<uint8_t>(sym));
            } else if (sym == 256) {
                break; // End of block
            } else {
                const int len_idx = sym - 257;
                if (len_idx < 0 || len_idx >= 29)
                    return false;
                uint32_t extra_l = 0;
                if (!br.ReadBits(kLenExtra[static_cast<std::size_t>(len_idx)], extra_l))
                    return false;
                const uint32_t match_len = kLenBase[static_cast<std::size_t>(len_idx)] + extra_l;

                int dsym = 0;
                if (!br.DecodeHuff(dist_table, dsym) || dsym < 0 || dsym >= 30)
                    return false;
                uint32_t extra_d = 0;
                if (!br.ReadBits(kDistExtra[static_cast<std::size_t>(dsym)], extra_d))
                    return false;
                const uint32_t dist = kDistBase[static_cast<std::size_t>(dsym)] + extra_d;

                if (dist == 0 || dist > out.size())
                    return false;

                const uint64_t room = max_output_bytes - out.size();
                const std::size_t emit = static_cast<std::size_t>(std::min<uint64_t>(match_len, room));
                const std::size_t dst_pos = out.size();
                out.resize(dst_pos + emit);
                uint8_t* dst = out.data() + dst_pos;
                const uint8_t* src_match = out.data() + (dst_pos - dist);

                if (dist >= emit) {
                    std::memcpy(dst, src_match, emit);
                } else {
                    for (std::size_t k = 0; k < emit; ++k) {
                        dst[k] = src_match[k];
                    }
                }
            }
        }
    }

    return true;
}

bool ListZipDdsEntries(
    const wchar_t*            zip_path,
    std::vector<ZipDdsEntry>& out_entries,
    uint32_t*                 out_encrypted_skipped)
{
    out_entries.clear();
    if (out_encrypted_skipped) *out_encrypted_skipped = 0;
    if (!zip_path) return false;

    HANDLE h = ::CreateFileW(zip_path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz{};
    if (!::GetFileSizeEx(h, &fsz) || fsz.QuadPart < 22) {
        ::CloseHandle(h);
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(fsz.QuadPart);

    // Search tail for EOCD signature 0x06054b50
    const uint64_t tail_len = std::min<uint64_t>(file_size, 65557ull);
    const uint64_t tail_off = file_size - tail_len;
    std::vector<uint8_t> tail(static_cast<std::size_t>(tail_len));
    if (!ReadFileRange(h, tail_off, tail.data(), tail_len)) {
        ::CloseHandle(h);
        return false;
    }

    std::size_t eocd_pos = static_cast<std::size_t>(-1);
    for (std::size_t i = tail.size() - 22; ; --i) {
        if (ReadU32(tail.data() + i) == 0x06054B50u) {
            const uint16_t comment_len = ReadU16(tail.data() + i + 20);
            if (i + 22u + comment_len == tail.size()) {
                eocd_pos = i;
                break;
            }
        }
        if (i == 0) break;
    }
    if (eocd_pos == static_cast<std::size_t>(-1)) {
        ::CloseHandle(h);
        return false;
    }

    uint64_t cd_entries = ReadU16(tail.data() + eocd_pos + 10);
    uint64_t cd_size    = ReadU32(tail.data() + eocd_pos + 12);
    uint64_t cd_offset  = ReadU32(tail.data() + eocd_pos + 16);

    // Check ZIP64 EOCD Locator immediately preceding EOCD (20 bytes, sig 0x07064b50)
    if ((cd_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) &&
        eocd_pos >= 20u &&
        ReadU32(tail.data() + eocd_pos - 20u) == 0x07064B50u)
    {
        const uint64_t z64_off = ReadU64(tail.data() + eocd_pos - 12u);
        if (z64_off + 56u <= file_size) {
            uint8_t z64[56]{};
            if (ReadFileRange(h, z64_off, z64, sizeof(z64)) && ReadU32(z64) == 0x06064B50u) {
                cd_entries = ReadU64(z64 + 32);
                cd_size    = ReadU64(z64 + 40);
                cd_offset  = ReadU64(z64 + 48);
            }
        }
    }

    if (cd_size == 0 || cd_offset > file_size || cd_size > file_size - cd_offset ||
        cd_size > 256ull * 1024 * 1024)
    {
        ::CloseHandle(h);
        return false;
    }

    std::vector<uint8_t> cd(static_cast<std::size_t>(cd_size));
    const bool ok = ReadFileRange(h, cd_offset, cd.data(), cd_size);
    ::CloseHandle(h);
    if (!ok) return false;

    std::size_t pos = 0;
    uint32_t enc_skipped = 0;
    for (uint64_t e = 0; e < cd_entries && pos + 46u <= cd.size(); ++e) {
        if (ReadU32(cd.data() + pos) != 0x02014B50u)
            return false; // Malformed central directory

        const uint16_t flags       = ReadU16(cd.data() + pos + 8);
        const uint16_t method      = ReadU16(cd.data() + pos + 10);
        uint64_t       comp_size   = ReadU32(cd.data() + pos + 20);
        uint64_t       uncomp_size = ReadU32(cd.data() + pos + 24);
        const uint16_t name_len    = ReadU16(cd.data() + pos + 28);
        const uint16_t extra_len   = ReadU16(cd.data() + pos + 30);
        const uint16_t comment_len = ReadU16(cd.data() + pos + 32);
        uint64_t       local_off   = ReadU32(cd.data() + pos + 42);

        const std::size_t next_pos = pos + 46u + name_len + extra_len + comment_len;
        if (next_pos > cd.size())
            return false;

        const char* name_ptr = reinterpret_cast<const char*>(cd.data() + pos + 46u);
        if (EndsWithDdsInsensitive(name_ptr, name_len)) {
            if ((flags & 1u) != 0) {
                ++enc_skipped;
            } else if (method == 0u || method == 8u) {
                // Parse ZIP64 extra field (header ID 0x0001) when any 32-bit field is saturated
                if (uncomp_size == 0xFFFFFFFFu || comp_size == 0xFFFFFFFFu || local_off == 0xFFFFFFFFu) {
                    const uint8_t* ex = cd.data() + pos + 46u + name_len;
                    std::size_t ex_pos = 0;
                    while (ex_pos + 4u <= extra_len) {
                        const uint16_t eid = ReadU16(ex + ex_pos);
                        const uint16_t esz = ReadU16(ex + ex_pos + 2u);
                        ex_pos += 4u;
                        if (ex_pos + esz > extra_len) break;
                        if (eid == 0x0001u) {
                            std::size_t zoff = 0;
                            if (uncomp_size == 0xFFFFFFFFu && zoff + 8u <= esz) {
                                uncomp_size = ReadU64(ex + ex_pos + zoff);
                                zoff += 8u;
                            }
                            if (comp_size == 0xFFFFFFFFu && zoff + 8u <= esz) {
                                comp_size = ReadU64(ex + ex_pos + zoff);
                                zoff += 8u;
                            }
                            if (local_off == 0xFFFFFFFFu && zoff + 8u <= esz) {
                                local_off = ReadU64(ex + ex_pos + zoff);
                            }
                            break;
                        }
                        ex_pos += esz;
                    }
                }

                if (uncomp_size > 128u && local_off + 30u < file_size) {
                    ZipDdsEntry ze{};
                    ze.internal_name.assign(name_ptr, name_len);
                    ze.local_header_offset = local_off;
                    ze.compressed_size     = comp_size;
                    ze.uncompressed_size   = uncomp_size;
                    ze.method              = method;
                    ze.flags               = flags;
                    out_entries.push_back(std::move(ze));
                }
            }
        }
        pos = next_pos;
    }

    if (out_encrypted_skipped) *out_encrypted_skipped = enc_skipped;
    return true;
}

bool ExtractZipEntryPrefix(
    const wchar_t*        zip_path,
    const ZipDdsEntry&    entry,
    uint64_t              max_output_bytes,
    std::vector<uint8_t>& out_bytes)
{
    out_bytes.clear();
    if (!zip_path || max_output_bytes == 0 || (entry.flags & 1u) != 0)
        return false;
    if (entry.method != 0u && entry.method != 8u)
        return false;

    HANDLE h = ::CreateFileW(zip_path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz{};
    if (!::GetFileSizeEx(h, &fsz)) {
        ::CloseHandle(h);
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(fsz.QuadPart);
    if (entry.local_header_offset + 30u > file_size) {
        ::CloseHandle(h);
        return false;
    }

    uint8_t lfh[30]{};
    if (!ReadFileRange(h, entry.local_header_offset, lfh, sizeof(lfh)) ||
        ReadU32(lfh) != 0x04034B50u)
    {
        ::CloseHandle(h);
        return false;
    }

    const uint16_t name_len  = ReadU16(lfh + 26);
    const uint16_t extra_len = ReadU16(lfh + 28);
    const uint64_t data_off  = entry.local_header_offset + 30ull + name_len + extra_len;
    if (data_off > file_size || entry.compressed_size > file_size - data_off) {
        ::CloseHandle(h);
        return false;
    }

    const uint64_t target_out = std::min<uint64_t>(max_output_bytes, entry.uncompressed_size);
    if (entry.method == 0u) {
        // Store: direct prefix read
        const uint64_t to_read = std::min<uint64_t>(target_out, entry.compressed_size);
        out_bytes.resize(static_cast<std::size_t>(to_read));
        const bool ok = ReadFileRange(h, data_off, out_bytes.data(), to_read);
        ::CloseHandle(h);
        if (!ok) out_bytes.clear();
        return ok;
    }

    // Deflate: bound compressed read for small header probes while reading full compressed stream for large mips
    // (a 148-byte header probe never needs > 64 KB of compressed stream even with dynamic Huffman tables).
    const uint64_t comp_read_cap = (target_out <= 512u)
        ? std::min<uint64_t>(entry.compressed_size, 65536ull)
        : entry.compressed_size;
    if (comp_read_cap > 256ull * 1024 * 1024) {
        ::CloseHandle(h);
        return false;
    }

    std::vector<uint8_t> comp(static_cast<std::size_t>(comp_read_cap));
    const bool ok = ReadFileRange(h, data_off, comp.data(), comp_read_cap);
    ::CloseHandle(h);
    if (!ok) return false;

    return InflateRawDeflatePrefix(comp.data(), comp.size(), target_out, out_bytes);
}

} // namespace vstc
