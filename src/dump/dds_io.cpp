// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Standard DX10 DDS Reader / Writer Implementation
// ═══════════════════════════════════════════════════════════════════
#include "dump/dds_io.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <cstdio>

#include "core/bcn_utils.h"

namespace vstc {

namespace {

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) noexcept {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint32_t kDdsMagic             = 0x20534444u; // "DDS "
constexpr uint32_t kDdsdCaps             = 0x00000001u;
constexpr uint32_t kDdsdHeight           = 0x00000002u;
constexpr uint32_t kDdsdWidth            = 0x00000004u;
constexpr uint32_t kDdsdPixelFormat      = 0x00001000u;
constexpr uint32_t kDdsdMipmapCount      = 0x00020000u;
constexpr uint32_t kDdsdLinearSize       = 0x00080000u;
constexpr uint32_t kDdsdDepth            = 0x00800000u;
constexpr uint32_t kDdpfFourCC           = 0x00000004u;
constexpr uint32_t kDdscapsTexture       = 0x00001000u;
constexpr uint32_t kDdscapsComplex       = 0x00000008u;
constexpr uint32_t kDdscapsMipmap        = 0x00400000u;
constexpr uint32_t kDdscaps2Cubemap      = 0x00000200u;
constexpr uint32_t kFourCCDX10           = MakeFourCC('D', 'X', '1', '0');
constexpr uint32_t kDx10DimTexture2D     = 3u;
constexpr uint32_t kDx10MiscTextureCube  = 0x00000004u;

#pragma pack(push, 1)
struct DDSPixelFormat {
    uint32_t size;
    uint32_t flags;
    uint32_t four_cc;
    uint32_t rgb_bit_count;
    uint32_t r_bit_mask;
    uint32_t g_bit_mask;
    uint32_t b_bit_mask;
    uint32_t a_bit_mask;
};

struct DDSHeader {
    uint32_t       size;
    uint32_t       flags;
    uint32_t       height;
    uint32_t       width;
    uint32_t       pitch_or_linear_size;
    uint32_t       depth;
    uint32_t       mip_map_count;
    uint32_t       reserved1[11];
    DDSPixelFormat ddspf;
    uint32_t       caps;
    uint32_t       caps2;
    uint32_t       caps3;
    uint32_t       caps4;
    uint32_t       reserved2;
};

struct DDSHeaderDXT10 {
    uint32_t dxgi_format;
    uint32_t resource_dimension;
    uint32_t misc_flag;
    uint32_t array_size;
    uint32_t misc_flags2;
};
#pragma pack(pop)

static_assert(sizeof(DDSPixelFormat) == 32);
static_assert(sizeof(DDSHeader) == 124);
static_assert(sizeof(DDSHeaderDXT10) == 20);

DXGI_FORMAT FourCCToDXGI(uint32_t fcc) noexcept {
    switch (fcc) {
        case MakeFourCC('D', 'X', 'T', '1'): return DXGI_FORMAT_BC1_UNORM;
        case MakeFourCC('D', 'X', 'T', '2'):
        case MakeFourCC('D', 'X', 'T', '3'): return DXGI_FORMAT_BC2_UNORM;
        case MakeFourCC('D', 'X', 'T', '4'):
        case MakeFourCC('D', 'X', 'T', '5'): return DXGI_FORMAT_BC3_UNORM;
        case MakeFourCC('A', 'T', 'I', '1'):
        case MakeFourCC('B', 'C', '4', 'U'): return DXGI_FORMAT_BC4_UNORM;
        case MakeFourCC('B', 'C', '4', 'S'): return DXGI_FORMAT_BC4_SNORM;
        case MakeFourCC('A', 'T', 'I', '2'):
        case MakeFourCC('B', 'C', '5', 'U'): return DXGI_FORMAT_BC5_UNORM;
        case MakeFourCC('B', 'C', '5', 'S'): return DXGI_FORMAT_BC5_SNORM;
        default:                             return DXGI_FORMAT_UNKNOWN;
    }
}

bool WriteAllBytes(HANDLE h, const void* data, DWORD bytes) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    DWORD remaining = bytes;
    while (remaining > 0) {
        DWORD written = 0;
        if (!::WriteFile(h, ptr, remaining, &written, nullptr) || written == 0)
            return false;
        ptr += written;
        remaining -= written;
    }
    return true;
}

bool ReadExactBytes(HANDLE h, void* dst, uint64_t bytes) noexcept {
    auto* ptr = static_cast<uint8_t*>(dst);
    uint64_t remaining = bytes;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(remaining, 64ull * 1024 * 1024));
        DWORD got = 0;
        if (!::ReadFile(h, ptr, chunk, &got, nullptr) || got == 0)
            return false;
        ptr += got;
        remaining -= got;
    }
    return true;
}

} // namespace

const char* FormatToString(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_BC1_TYPELESS:   return "BC1_TYPELESS";
        case DXGI_FORMAT_BC1_UNORM:      return "BC1_UNORM";
        case DXGI_FORMAT_BC1_UNORM_SRGB: return "BC1_UNORM_SRGB";
        case DXGI_FORMAT_BC2_TYPELESS:   return "BC2_TYPELESS";
        case DXGI_FORMAT_BC2_UNORM:      return "BC2_UNORM";
        case DXGI_FORMAT_BC2_UNORM_SRGB: return "BC2_UNORM_SRGB";
        case DXGI_FORMAT_BC3_TYPELESS:   return "BC3_TYPELESS";
        case DXGI_FORMAT_BC3_UNORM:      return "BC3_UNORM";
        case DXGI_FORMAT_BC3_UNORM_SRGB: return "BC3_UNORM_SRGB";
        case DXGI_FORMAT_BC4_TYPELESS:   return "BC4_TYPELESS";
        case DXGI_FORMAT_BC4_UNORM:      return "BC4_UNORM";
        case DXGI_FORMAT_BC4_SNORM:      return "BC4_SNORM";
        case DXGI_FORMAT_BC5_TYPELESS:   return "BC5_TYPELESS";
        case DXGI_FORMAT_BC5_UNORM:      return "BC5_UNORM";
        case DXGI_FORMAT_BC5_SNORM:      return "BC5_SNORM";
        case DXGI_FORMAT_BC7_TYPELESS:   return "BC7_TYPELESS";
        case DXGI_FORMAT_BC7_UNORM:      return "BC7_UNORM";
        case DXGI_FORMAT_BC7_UNORM_SRGB: return "BC7_UNORM_SRGB";
        default:                         return "UNKNOWN";
    }
}

std::wstring MakeDumpDDSFilename(uint64_t fingerprint, const D3D11_TEXTURE2D_DESC& desc) {
    wchar_t buf[128]{};
    const char* fmt = FormatToString(desc.Format);
    std::swprintf(buf, std::size(buf), L"%016llx_%ux%u_%hs.dds",
                  static_cast<unsigned long long>(fingerprint),
                  desc.Width, desc.Height, fmt);
    return buf;
}

bool WriteDDSFile(
    const wchar_t*              path,
    const D3D11_TEXTURE2D_DESC& desc,
    const uint8_t*              mip_data,
    uint32_t                    mip_data_bytes,
    uint64_t*                   out_file_bytes)
{
    if (!path || !mip_data || mip_data_bytes == 0 || desc.Width == 0 || desc.Height == 0)
        return false;

    const uint64_t expected = bcn::TotalMipChainSize(desc.Format, desc.Width, desc.Height, desc.MipLevels);
    if (expected == 0 || mip_data_bytes < expected)
        return false;

    DDSHeader hdr{};
    hdr.size                 = sizeof(DDSHeader);
    hdr.flags                = kDdsdCaps | kDdsdHeight | kDdsdWidth | kDdsdPixelFormat |
                               kDdsdLinearSize | (desc.MipLevels > 1u ? kDdsdMipmapCount : 0u);
    hdr.height               = desc.Height;
    hdr.width                = desc.Width;
    hdr.pitch_or_linear_size = bcn::SliceSize(desc.Format, desc.Width, desc.Height);
    hdr.depth                = 1u;
    hdr.mip_map_count        = std::max(1u, desc.MipLevels);
    hdr.ddspf.size           = sizeof(DDSPixelFormat);
    hdr.ddspf.flags          = kDdpfFourCC;
    hdr.ddspf.four_cc        = kFourCCDX10;
    hdr.caps                 = kDdscapsTexture | (desc.MipLevels > 1u ? (kDdscapsComplex | kDdscapsMipmap) : 0u);

    DDSHeaderDXT10 dxt10{};
    dxt10.dxgi_format        = static_cast<uint32_t>(desc.Format);
    dxt10.resource_dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
    dxt10.array_size         = std::max(1u, desc.ArraySize);

    HANDLE h = ::CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    const bool ok =
        WriteAllBytes(h, &kDdsMagic, sizeof(kDdsMagic)) &&
        WriteAllBytes(h, &hdr, sizeof(hdr)) &&
        WriteAllBytes(h, &dxt10, sizeof(dxt10)) &&
        WriteAllBytes(h, mip_data, static_cast<DWORD>(expected));

    ::CloseHandle(h);
    if (!ok) {
        ::DeleteFileW(path);
        return false;
    }
    if (out_file_bytes) {
        *out_file_bytes = sizeof(kDdsMagic) + sizeof(hdr) + sizeof(dxt10) + expected;
    }
    return true;
}

bool ParseDDSHeaderFromMemory(
    const uint8_t*        data,
    std::size_t           data_size,
    D3D11_TEXTURE2D_DESC& out_desc,
    uint32_t&             out_header_bytes) noexcept
{
    out_desc = {};
    out_header_bytes = 0;
    if (!data || data_size < sizeof(uint32_t) + sizeof(DDSHeader))
        return false;

    uint32_t magic = 0;
    DDSHeader hdr{};
    std::memcpy(&magic, data, sizeof(magic));
    std::memcpy(&hdr, data + sizeof(magic), sizeof(hdr));
    if (magic != kDdsMagic || hdr.size != sizeof(DDSHeader))
        return false;

    if (hdr.width == 0 || hdr.height == 0 ||
        (hdr.caps2 & kDdscaps2Cubemap) != 0 ||
        ((hdr.flags & kDdsdDepth) != 0 && hdr.depth > 1u))
    {
        return false;
    }

    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t array_size = 1u;
    uint32_t header_bytes = static_cast<uint32_t>(sizeof(magic) + sizeof(hdr));

    if ((hdr.ddspf.flags & kDdpfFourCC) != 0 && hdr.ddspf.four_cc == kFourCCDX10) {
        if (data_size < header_bytes + sizeof(DDSHeaderDXT10))
            return false;
        DDSHeaderDXT10 dxt10{};
        std::memcpy(&dxt10, data + header_bytes, sizeof(dxt10));
        if (dxt10.resource_dimension != kDx10DimTexture2D ||
            (dxt10.misc_flag & kDx10MiscTextureCube) != 0 ||
            dxt10.array_size == 0u)
        {
            return false;
        }
        fmt = static_cast<DXGI_FORMAT>(dxt10.dxgi_format);
        array_size = dxt10.array_size;
        header_bytes += static_cast<uint32_t>(sizeof(dxt10));
    } else if ((hdr.ddspf.flags & kDdpfFourCC) != 0) {
        fmt = FourCCToDXGI(hdr.ddspf.four_cc);
    }

    const uint32_t mips = ((hdr.flags & kDdsdMipmapCount) != 0 || hdr.mip_map_count > 1u)
        ? std::max(1u, hdr.mip_map_count)
        : 1u;
    if (!bcn::IsSupportedBCn(fmt) || array_size != 1u || mips > 16u)
        return false;

    out_desc.Width            = hdr.width;
    out_desc.Height           = hdr.height;
    out_desc.MipLevels        = mips;
    out_desc.ArraySize        = array_size;
    out_desc.Format           = fmt;
    out_desc.SampleDesc.Count = 1;
    out_desc.Usage            = D3D11_USAGE_DEFAULT;
    out_desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    out_header_bytes          = header_bytes;
    return true;
}

bool ReadDDSTopMipsFromMemory(
    const uint8_t*        data,
    std::size_t           data_size,
    uint32_t              first_mip,
    uint32_t              mip_count,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_bytes,
    bool                  allow_partial_tail)
{
    out_mip_bytes.clear();
    if (!data || mip_count == 0) return false;

    uint32_t header_bytes = 0;
    if (!ParseDDSHeaderFromMemory(data, data_size, out_desc, header_bytes))
        return false;
    if (first_mip >= out_desc.MipLevels)
        return false;

    const uint64_t remaining = static_cast<uint64_t>(data_size) - header_bytes;
    if (!allow_partial_tail) {
        const uint64_t total_payload_bytes = bcn::TotalMipChainSize64(
            out_desc.Format, out_desc.Width, out_desc.Height, out_desc.MipLevels);
        if (total_payload_bytes == 0 || remaining < total_payload_bytes)
            return false;
    }

    uint64_t skip_bytes = 0;
    for (uint32_t m = 0; m < first_mip; ++m) {
        skip_bytes += bcn::SliceSize(out_desc.Format,
                                     bcn::MipWidth(out_desc.Width, m),
                                     bcn::MipHeight(out_desc.Height, m));
    }
    const uint32_t end_mip = (mip_count > out_desc.MipLevels - first_mip)
        ? out_desc.MipLevels
        : (first_mip + mip_count);
    uint64_t read_bytes = 0;
    for (uint32_t m = first_mip; m < end_mip; ++m) {
        read_bytes += bcn::SliceSize(out_desc.Format,
                                     bcn::MipWidth(out_desc.Width, m),
                                     bcn::MipHeight(out_desc.Height, m));
    }

    if (read_bytes == 0 || skip_bytes + read_bytes > remaining)
        return false;

    out_mip_bytes.resize(static_cast<std::size_t>(read_bytes));
    std::memcpy(out_mip_bytes.data(),
                data + header_bytes + static_cast<std::size_t>(skip_bytes),
                static_cast<std::size_t>(read_bytes));
    return true;
}

bool ReadDDSTopMips(
    const wchar_t*        path,
    uint32_t              first_mip,
    uint32_t              mip_count,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_bytes)
{
    out_mip_bytes.clear();
    if (!path || mip_count == 0) return false;

    HANDLE h = ::CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER file_size{};
    if (!::GetFileSizeEx(h, &file_size) || file_size.QuadPart <= 128) {
        ::CloseHandle(h);
        return false;
    }

    uint32_t magic = 0;
    DDSHeader hdr{};
    if (!ReadExactBytes(h, &magic, sizeof(magic)) || magic != kDdsMagic ||
        !ReadExactBytes(h, &hdr, sizeof(hdr)) || hdr.size != sizeof(DDSHeader))
    {
        ::CloseHandle(h);
        return false;
    }

    if (hdr.width == 0 || hdr.height == 0 ||
        (hdr.caps2 & kDdscaps2Cubemap) != 0 ||
        ((hdr.flags & kDdsdDepth) != 0 && hdr.depth > 1u))
    {
        ::CloseHandle(h);
        return false;
    }

    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t array_size = 1u;
    uint64_t header_bytes = sizeof(magic) + sizeof(hdr);

    if ((hdr.ddspf.flags & kDdpfFourCC) != 0 && hdr.ddspf.four_cc == kFourCCDX10) {
        DDSHeaderDXT10 dxt10{};
        if (!ReadExactBytes(h, &dxt10, sizeof(dxt10)) ||
            dxt10.resource_dimension != kDx10DimTexture2D ||
            (dxt10.misc_flag & kDx10MiscTextureCube) != 0 ||
            dxt10.array_size == 0u)
        {
            ::CloseHandle(h);
            return false;
        }
        fmt = static_cast<DXGI_FORMAT>(dxt10.dxgi_format);
        array_size = dxt10.array_size;
        header_bytes += sizeof(dxt10);
    } else if ((hdr.ddspf.flags & kDdpfFourCC) != 0) {
        fmt = FourCCToDXGI(hdr.ddspf.four_cc);
    }

    const uint32_t mips = ((hdr.flags & kDdsdMipmapCount) != 0 || hdr.mip_map_count > 1u)
        ? std::max(1u, hdr.mip_map_count)
        : 1u;
    if (!bcn::IsSupportedBCn(fmt) || array_size != 1u || mips > 16u || first_mip >= mips) {
        ::CloseHandle(h);
        return false;
    }

    const uint64_t total_payload_bytes = bcn::TotalMipChainSize64(fmt, hdr.width, hdr.height, mips);
    const uint64_t remaining = static_cast<uint64_t>(file_size.QuadPart) - header_bytes;
    if (total_payload_bytes == 0 || remaining < total_payload_bytes) {
        ::CloseHandle(h);
        return false;
    }

    uint64_t skip_bytes = 0;
    for (uint32_t m = 0; m < first_mip; ++m) {
        skip_bytes += bcn::SliceSize(fmt, bcn::MipWidth(hdr.width, m), bcn::MipHeight(hdr.height, m));
    }
    const uint32_t end_mip = (mip_count > mips - first_mip) ? mips : (first_mip + mip_count);
    uint64_t read_bytes = 0;
    for (uint32_t m = first_mip; m < end_mip; ++m) {
        read_bytes += bcn::SliceSize(fmt, bcn::MipWidth(hdr.width, m), bcn::MipHeight(hdr.height, m));
    }

    if (skip_bytes > 0) {
        LARGE_INTEGER dist{};
        dist.QuadPart = static_cast<LONGLONG>(skip_bytes);
        if (!::SetFilePointerEx(h, dist, nullptr, FILE_CURRENT)) {
            ::CloseHandle(h);
            return false;
        }
    }

    out_mip_bytes.resize(static_cast<std::size_t>(read_bytes));
    const bool ok = ReadExactBytes(h, out_mip_bytes.data(), read_bytes);
    ::CloseHandle(h);
    if (!ok) {
        out_mip_bytes.clear();
        return false;
    }

    out_desc = {};
    out_desc.Width            = hdr.width;
    out_desc.Height           = hdr.height;
    out_desc.MipLevels        = mips;
    out_desc.ArraySize        = array_size;
    out_desc.Format           = fmt;
    out_desc.SampleDesc.Count = 1;
    out_desc.Usage            = D3D11_USAGE_DEFAULT;
    out_desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    return true;
}

bool ReadDDSFile(
    const wchar_t*        path,
    D3D11_TEXTURE2D_DESC& out_desc,
    std::vector<uint8_t>& out_mip_data)
{
    return ReadDDSTopMips(path, 0u, UINT32_MAX, out_desc, out_mip_data);
}

} // namespace vstc
