#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC-DCS  –  Standard DX10/DX9 DDS Reader / Writer Helpers
// ═══════════════════════════════════════════════════════════════════
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <d3d11.h>
#include <dxgi.h>

namespace vstc {

/// Human-readable short string for supported DXGI BCn formats (e.g. "BC7_UNORM").
const char* FormatToString(DXGI_FORMAT fmt) noexcept;

/// Build a canonical tightly packed DDS filename: `<16hex>_<W>x<H>_<FMT>.dds`.
std::wstring MakeDumpDDSFilename(uint64_t fingerprint, const D3D11_TEXTURE2D_DESC& desc);

/// Write a standard DX10 DDS texture file (`mip_data` tightly packed Mip 0..N-1).
/// Computes total bytes written into `out_file_bytes` on success.
bool WriteDDSFile(
    const wchar_t*              path,
    const D3D11_TEXTURE2D_DESC& desc,
    const uint8_t*              mip_data,
    uint32_t                    mip_data_bytes,
    uint64_t*                   out_file_bytes = nullptr);

/// Parse only the DDS header (128 or 148 bytes) from memory to inspect dimensions,
/// format, and mip count before decompressing or reading mip payloads.
bool ParseDDSHeaderFromMemory(
    const uint8_t*        data,
    std::size_t           data_size,
    D3D11_TEXTURE2D_DESC& out_desc,
    uint32_t&             out_header_bytes) noexcept;

/// Parse DDS top-N mips directly from an in-memory buffer (e.g. extracted from a DCS `.zip`).
/// When `allow_partial_tail` is true, `data_size` only needs to cover up through
/// `first_mip + mip_count - 1` (enabling early-stop Inflate).
bool ReadDDSTopMipsFromMemory(
    const uint8_t*        data,
    std::size_t           data_size,
    uint32_t              first_mip,
    uint32_t              mip_count,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_bytes,
    bool                  allow_partial_tail = false);

/// Read a DX10 (or common FourCC) DDS texture file into a tightly packed mip buffer.
/// Extracts `desc.Width`, `desc.Height`, `desc.MipLevels`, `desc.ArraySize`, `desc.Format`.
bool ReadDDSFile(
    const wchar_t*        path,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_data);

/// Fast header + top-N mips DDS reader (e.g. `first_mip=1, mip_count=2` for fingerprinting).
/// Validates full file integrity using 64-bit math.
bool ReadDDSTopMips(
    const wchar_t*        path,
    uint32_t              first_mip,
    uint32_t              mip_count,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_bytes);

} // namespace vstc
