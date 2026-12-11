#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Standard DX10 DDS Reader / Writer Helpers
// ═══════════════════════════════════════════════════════════════════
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

/// Read a DX10 (or common FourCC) DDS texture file into a tightly packed mip buffer.
/// Extracts `desc.Width`, `desc.Height`, `desc.MipLevels`, `desc.ArraySize`, `desc.Format`.
bool ReadDDSFile(
    const wchar_t*        path,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_data);

/// Fast header + top-N mips DDS reader (e.g. `max_mips = 3` for Mip 0..2, or `skip_mip0 = true`
/// when only Mip 1..2 are needed for fingerprinting). Validates full file integrity using 64-bit math.
bool ReadDDSTopMips(
    const wchar_t*        path,
    uint32_t              first_mip,
    uint32_t              mip_count,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_bytes);

} // namespace vstc
