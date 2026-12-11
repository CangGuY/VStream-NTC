#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  LZ4 compressed mip-0 system-RAM cache
// ═══════════════════════════════════════════════════════════════════
//
//  Provides compress / decompress wrappers around LZ4 for capturing
//  and restoring Mip 0 data.  Operates entirely in CPU memory.
//
//  Usage:
//    • At CreateTexture2D time:  CompressMip0()  → stores into
//      ManagedTexture::mip0_cache
//    • At upgrade time:  DecompressMip0() → writes raw BCn data
//      into a caller-provided buffer (staging slot or pinned RAM)
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <cstring>
#include <vector>

#include <lz4.h>

#include "core/managed_texture.h"
#include "core/vstc_log.h"

namespace vstc {

class LZ4Cache {
public:
    // ── Compress raw BCn mip-0 data into the ManagedTexture cache ─
    //  `src` points to the raw BCn pixel data of Mip 0.
    //  `src_size` is the uncompressed byte count.
    //  `row_pitch` is the BCn row pitch of Mip 0.
    //  Returns true on success.
    static bool CompressMip0(
        ManagedTexture& tex,
        const void*     src,
        uint32_t        src_size,
        uint32_t        row_pitch)
    {
        if (!src || src_size == 0) return false;

        std::lock_guard lock(tex.mip0_mutex);
        const int max_dst = LZ4_compressBound(static_cast<int>(src_size));
        if (max_dst <= 0) return false;

        tex.mip0_cache.data.resize(static_cast<std::size_t>(max_dst));

        const int compressed_size = LZ4_compress_default(
            static_cast<const char*>(src),
            reinterpret_cast<char*>(tex.mip0_cache.data.data()),
            static_cast<int>(src_size),
            max_dst);

        if (compressed_size <= 0) {
            VSTC_WARN("LZ4", "Compression failed for tex id=%u", tex.id);
            tex.mip0_cache.data.clear();
            tex.mip0_compressed_bytes.store(0, std::memory_order_relaxed);
            return false;
        }

        tex.mip0_cache.data.resize(static_cast<std::size_t>(compressed_size));
        tex.mip0_cache.data.shrink_to_fit();
        tex.mip0_cache.uncompressed_size = src_size;
        tex.mip0_cache.row_pitch         = row_pitch;
        tex.mip0_compressed_bytes.store(static_cast<uint32_t>(compressed_size),
                                        std::memory_order_relaxed);

        if (tex.id <= 16 || (tex.id % 100) == 0) {
            float ratio = static_cast<float>(src_size) / static_cast<float>(compressed_size);
            VSTC_LOG("LZ4", "Compressed mip0 for tex id=%u: %u → %u bytes (%.1fx)",
                     tex.id, src_size, compressed_size, ratio);
        }
        return true;
    }

    // ── Decompress mip-0 data from the cache into a destination ───
    //  `dst` must have room for at least mip0_cache.uncompressed_size bytes.
    //  Returns actual decompressed size, or 0 on failure.
    static uint32_t DecompressMip0(
        const ManagedTexture& tex,
        void*                 dst,
        uint32_t              dst_capacity)
    {
        std::lock_guard lock(tex.mip0_mutex);
        if (tex.mip0_cache.data.empty() || !dst) return 0;

        const int result = LZ4_decompress_safe(
            reinterpret_cast<const char*>(tex.mip0_cache.data.data()),
            static_cast<char*>(dst),
            static_cast<int>(tex.mip0_cache.data.size()),
            static_cast<int>(dst_capacity));

        if (result <= 0) {
            VSTC_WARN("LZ4", "Decompression failed for tex id=%u", tex.id);
            return 0;
        }

        return static_cast<uint32_t>(result);
    }

    // ── Query compressed storage size for a texture ───────────────
    static uint32_t CompressedSize(const ManagedTexture& tex) noexcept {
        return static_cast<uint32_t>(tex.mip0_cache.data.size());
    }
};

} // namespace vstc
