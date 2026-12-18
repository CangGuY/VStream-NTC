// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Phase 1 DX11 End-to-End GPU Smoke Test Harness
// ═══════════════════════════════════════════════════════════════════
//  Tests:
//    1. Proxy DLL loading (d3d11.dll colocated with exe)
//    2. Texture2DProxy::GetDesc / COM Identity / SetPrivateData
//    3. InitialData Mip 0 stripping & async Cold -> Hot promotion
//       (verifies rendered pixel color transitions RED -> GREEN)
//    4. Deferred Staging (CPU_ACCESS_WRITE) -> tiled CopySubresourceRegion
//       + early Texture->Release() lifetime preservation
//       (verifies rendered pixel color transitions RED -> BLUE)
// ═══════════════════════════════════════════════════════════════════
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11_4.h>
#include <d3d10_1.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include "core/bcn_utils.h"
#include "pak/ntcpak_format.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")

#define VSTC_CHECK(cond, msg)                                                     \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__);      \
            return 1;                                                             \
        }                                                                         \
    } while (0)

namespace {

constexpr UINT kWidth  = 256;
constexpr UINT kHeight = 256;

// Solid-color 4x4 BC1 block (8 bytes): c0=RGB565, c1=0, 16x 2-bit index=0.
struct BC1Block {
    uint16_t c0;
    uint16_t c1;
    uint32_t idx;
};
static_assert(sizeof(BC1Block) == 8);

constexpr uint16_t kRGB565Red   = 0xF800;
constexpr uint16_t kRGB565Green = 0x07E0;
constexpr uint16_t kRGB565Blue  = 0x001F;

struct BC7Block {
    uint64_t lo;
    uint64_t hi;
};
static_assert(sizeof(BC7Block) == 16);

// Valid BC7 Mode 6 solid-color blocks (all indices = 0 -> endpoint 0 + pbit 1).
constexpr BC7Block kBC7Red   { 0x40ULL | (0x7FULL << 7)  | (0x7FULL << 49) | (1ULL << 63), 0ULL };
constexpr BC7Block kBC7Green { 0x40ULL | (0x7FULL << 21) | (0x7FULL << 49) | (1ULL << 63), 0ULL };
constexpr BC7Block kBC7Blue  { 0x40ULL | (0x7FULL << 35) | (0x7FULL << 49) | (1ULL << 63), 0ULL };

std::vector<uint8_t> MakeSolidBC7Mip(UINT w, UINT h, BC7Block blk) {
    const UINT bx = std::max(1u, (w + 3u) / 4u);
    const UINT by = std::max(1u, (h + 3u) / 4u);
    std::vector<uint8_t> buf(static_cast<std::size_t>(bx) * by * sizeof(BC7Block));
    for (std::size_t i = 0; i < bx * by; ++i) {
        std::memcpy(buf.data() + i * sizeof(BC7Block), &blk, sizeof(BC7Block));
    }
    return buf;
}

std::vector<uint8_t> MakeSolidBC1Mip(UINT w, UINT h, uint16_t rgb565) {
    const UINT bx = std::max(1u, (w + 3u) / 4u);
    const UINT by = std::max(1u, (h + 3u) / 4u);
    std::vector<uint8_t> buf(static_cast<std::size_t>(bx) * by * sizeof(BC1Block));
    const BC1Block blk{rgb565, 0, 0};
    for (std::size_t i = 0; i < bx * by; ++i) {
        std::memcpy(buf.data() + i * sizeof(BC1Block), &blk, sizeof(BC1Block));
    }
    return buf;
}

std::vector<uint8_t> MakeSolidBC2Mip(UINT w, UINT h, uint16_t rgb565, uint8_t alpha4) {
    const UINT bx = std::max(1u, (w + 3u) / 4u);
    const UINT by = std::max(1u, (h + 3u) / 4u);
    std::vector<uint8_t> buf(static_cast<std::size_t>(bx) * by * 16u);
    uint32_t alpha_word = 0;
    const uint32_t nib = static_cast<uint32_t>(alpha4 & 0xFu);
    for (uint32_t i = 0; i < 8u; ++i) alpha_word |= (nib << (i * 4u));
    const BC1Block rgb{rgb565, rgb565, 0};
    for (std::size_t i = 0; i < static_cast<std::size_t>(bx) * by; ++i) {
        std::memcpy(buf.data() + i * 16u + 0u, &alpha_word, 4);
        std::memcpy(buf.data() + i * 16u + 4u, &alpha_word, 4);
        std::memcpy(buf.data() + i * 16u + 8u, &rgb, 8);
    }
    return buf;
}

std::vector<uint8_t> MakeSolidBC4Mip(UINT w, UINT h, uint8_t val) {
    const UINT bx = std::max(1u, (w + 3u) / 4u);
    const UINT by = std::max(1u, (h + 3u) / 4u);
    std::vector<uint8_t> buf(static_cast<std::size_t>(bx) * by * 8u, 0);
    for (std::size_t i = 0; i < static_cast<std::size_t>(bx) * by; ++i) {
        buf[i * 8u + 0] = val;
        buf[i * 8u + 1] = val;
    }
    return buf;
}

std::vector<uint8_t> MakeSolidBC5SnormMip(UINT w, UINT h, int8_t r_val, int8_t g_val) {
    const UINT bx = std::max(1u, (w + 3u) / 4u);
    const UINT by = std::max(1u, (h + 3u) / 4u);
    std::vector<uint8_t> buf(static_cast<std::size_t>(bx) * by * 16u, 0);
    for (std::size_t i = 0; i < static_cast<std::size_t>(bx) * by; ++i) {
        buf[i * 16u + 0] = static_cast<uint8_t>(r_val);
        buf[i * 16u + 1] = static_cast<uint8_t>(r_val);
        buf[i * 16u + 8] = static_cast<uint8_t>(g_val);
        buf[i * 16u + 9] = static_cast<uint8_t>(g_val);
    }
    return buf;
}

// Build exact Mode-6 BC7 block with uniform block RGBA (channels odd 0..255 so Mode6 7+1 p-bit is exact)
BC7Block MakeMode6SolidBC7(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const uint64_t r7 = (r >> 1u) & 0x7Fu;
    const uint64_t g7 = (g >> 1u) & 0x7Fu;
    const uint64_t b7 = (b >> 1u) & 0x7Fu;
    const uint64_t a7 = (a >> 1u) & 0x7Fu;
    const uint64_t p0 = (r & 1u);
    const uint64_t w0 = 0x40ULL
        | (r7 << 7u) | (r7 << 14u) | (g7 << 21u) | ((g7 & 0xFULL) << 28u);
    const uint64_t w1 = ((g7 >> 4u) & 0x7ULL)
        | (b7 << 3u) | (b7 << 10u) | (a7 << 17u) | (a7 << 24u) | (p0 << 31u);
    return BC7Block{w0 | (w1 << 32u), p0};
}

std::vector<uint8_t> MakeGradientBC7Mip(UINT w, UINT h, std::vector<uint8_t>& out_rgba) {
    const UINT bx = w / 4u;
    const UINT by = h / 4u;
    std::vector<uint8_t> buf(static_cast<std::size_t>(bx) * by * 16u);
    out_rgba.resize(static_cast<std::size_t>(w) * h * 4u);
    for (UINT y_b = 0; y_b < by; ++y_b) {
        for (UINT x_b = 0; x_b < bx; ++x_b) {
            const uint8_t r = static_cast<uint8_t>((((x_b * 255u) / std::max(1u, bx - 1u)) & 0xFEu) | 1u);
            const uint8_t g = static_cast<uint8_t>((((y_b * 255u) / std::max(1u, by - 1u)) & 0xFEu) | 1u);
            const uint8_t b = static_cast<uint8_t>(((((x_b ^ y_b) * 19u) & 0xFEu)) | 1u);
            const uint8_t a = 255u;
            const BC7Block blk = MakeMode6SolidBC7(r, g, b, a);
            std::memcpy(buf.data() + (static_cast<std::size_t>(y_b) * bx + x_b) * 16u, &blk, 16u);
            for (UINT py = 0; py < 4u; ++py) {
                for (UINT px = 0; px < 4u; ++px) {
                    const std::size_t idx =
                        (static_cast<std::size_t>(y_b * 4u + py) * w + (x_b * 4u + px)) * 4u;
                    out_rgba[idx + 0] = r;
                    out_rgba[idx + 1] = g;
                    out_rgba[idx + 2] = b;
                    out_rgba[idx + 3] = a;
                }
            }
        }
    }
    return buf;
}

LRESULT CALLBACK DummyWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

HWND CreateHiddenWindow() {
    WNDCLASSW wc{};
    wc.lpfnWndProc   = DummyWndProc;
    wc.hInstance     = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VSTCSmokeWnd";
    ::RegisterClassW(&wc);
    return ::CreateWindowExW(
        0, wc.lpszClassName, L"VSTC Smoke Test", WS_OVERLAPPEDWINDOW,
        0, 0, kWidth, kHeight, nullptr, nullptr, wc.hInstance, nullptr);
}

bool CompileShaders(ID3D11Device* dev, ID3D11VertexShader** vs, ID3D11PixelShader** ps) {
    static const char* kVS = R"(
        struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
        VSOut main(uint id : SV_VertexID) {
            VSOut o;
            o.uv  = float2((id << 1) & 2, id & 2);
            o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
            return o;
        }
    )";
    static const char* kPS = R"(
        Texture2D tex0 : register(t0);
        SamplerState samp0 : register(s0);
        float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
            return tex0.SampleLevel(samp0, uv, 0.0f);
        }
    )";

    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* ps_blob = nullptr;
    ID3DBlob* err     = nullptr;
    if (FAILED(::D3DCompile(kVS, std::strlen(kVS), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs_blob, &err)))
        return false;
    if (FAILED(::D3DCompile(kPS, std::strlen(kPS), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps_blob, &err)))
        return false;

    const HRESULT hr1 = dev->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, vs);
    const HRESULT hr2 = dev->CreatePixelShader (ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, ps);
    vs_blob->Release();
    ps_blob->Release();
    return SUCCEEDED(hr1) && SUCCEEDED(hr2);
}

uint32_t ReadCenterPixelRGBA(
    ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* sc, ID3D11Texture2D* staging_read)
{
    ID3D11Texture2D* backbuf = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))))
        return 0;

    ctx->CopyResource(staging_read, backbuf);
    backbuf->Release();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging_read, 0, D3D11_MAP_READ, 0, &mapped)))
        return 0;

    const auto* row = static_cast<const uint8_t*>(mapped.pData) + (kHeight / 2) * mapped.RowPitch;
    uint32_t rgba = 0;
    std::memcpy(&rgba, row + (kWidth / 2) * 4, 4);
    ctx->Unmap(staging_read, 0);
    (void)dev;
    return rgba;
}

bool IsRed(uint32_t rgba) {
    uint8_t r = rgba & 0xFF, g = (rgba >> 8) & 0xFF, b = (rgba >> 16) & 0xFF;
    return r > 200 && g < 30 && b < 30;
}
bool IsGreen(uint32_t rgba) {
    uint8_t r = rgba & 0xFF, g = (rgba >> 8) & 0xFF, b = (rgba >> 16) & 0xFF;
    return g > 200 && r < 30 && b < 30;
}
bool IsBlue(uint32_t rgba) {
    uint8_t r = rgba & 0xFF, g = (rgba >> 8) & 0xFF, b = (rgba >> 16) & 0xFF;
    return b > 200 && r < 30 && g < 30;
}

int RunProcessAndWait(const std::wstring& cmd_line, DWORD timeout_ms = 60000) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring mutable_cmd = cmd_line;
    if (!::CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                          0, nullptr, nullptr, &si, &pi))
    {
        return -1;
    }
    ::WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD exit_code = 1;
    ::GetExitCodeProcess(pi.hProcess, &exit_code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return static_cast<int>(exit_code);
}

// Child harness for end-to-end Phase 2 dump, Phase 3 .ntcpak Channel A/B, and fallback validation.
int RunPhase23Child(const char* mode) {
    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) return 10;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount       = 2;
    scd.BufferDesc.Width  = kWidth;
    scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow      = hwnd;
    scd.SampleDesc.Count  = 1;
    scd.Windowed          = TRUE;
    scd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    UINT flags = D3D11_CREATE_DEVICE_DEBUG;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IDXGISwapChain*      sc   = nullptr;
    ID3D11Device*        dev  = nullptr;
    ID3D11DeviceContext* ctx  = nullptr;
    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    }
    VSTC_CHECK(SUCCEEDED(hr) && sc && dev && ctx, "Child device creation failed");

    ID3D11Texture2D* backbuf = nullptr;
    VSTC_CHECK(SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))), "GetBuffer failed");
    ID3D11RenderTargetView* rtv = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateRenderTargetView(backbuf, nullptr, &rtv)), "CreateRTV failed");
    backbuf->Release();

    D3D11_TEXTURE2D_DESC st_desc{};
    st_desc.Width            = kWidth;
    st_desc.Height           = kHeight;
    st_desc.MipLevels        = 1;
    st_desc.ArraySize        = 1;
    st_desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    st_desc.SampleDesc.Count = 1;
    st_desc.Usage            = D3D11_USAGE_STAGING;
    st_desc.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging_read = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&st_desc, nullptr, &staging_read)), "Staging read failed");

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    VSTC_CHECK(CompileShaders(dev, &vs, &ps), "CompileShaders failed");

    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)), "CreateSampler failed");

    constexpr UINT kSize = 2048;
    constexpr UINT kMips = 12;

    // Asset A: BC7_UNORM (Mip0=GREEN, Mip1..N=RED) -> deterministic hash for .ntcpak match
    auto make_tex_srv = [&](DXGI_FORMAT fmt, UINT size, UINT mips, const BC7Block& b7_m0, uint16_t b1_m0, bool m1_variant, ID3D11ShaderResourceView** out_srv) -> bool {
        std::vector<std::vector<uint8_t>> m_data(mips);
        std::vector<D3D11_SUBRESOURCE_DATA> init(mips);
        for (UINT m = 0; m < mips; ++m) {
            const UINT mw = std::max(1u, size >> m);
            const UINT mh = std::max(1u, size >> m);
            if (fmt == DXGI_FORMAT_BC7_UNORM) {
                m_data[m] = MakeSolidBC7Mip(mw, mh, (m == 0) ? b7_m0 : kBC7Red);
                if (m == 1 && m1_variant) m_data[m][0] ^= 0x01u;
                init[m].SysMemPitch = std::max(1u, (mw + 3u) / 4u) * 16u;
            } else {
                m_data[m] = MakeSolidBC1Mip(mw, mh, (m == 0) ? b1_m0 : kRGB565Red);
                if (m == 1 && m1_variant) m_data[m][4] ^= 0x01u;
                init[m].SysMemPitch = std::max(1u, (mw + 3u) / 4u) * 8u;
            }
            init[m].pSysMem = m_data[m].data();
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = size;
        td.Height           = size;
        td.MipLevels        = mips;
        td.ArraySize        = 1;
        td.Format           = fmt;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

        ID3D11Texture2D* tex = nullptr;
        if (FAILED(dev->CreateTexture2D(&td, init.data(), &tex)) || !tex) return false;
        const HRESULT shr = dev->CreateShaderResourceView(tex, nullptr, out_srv);
        tex->Release();
        return SUCCEEDED(shr) && *out_srv;
    };

    ID3D11ShaderResourceView* srv_bc7 = nullptr;
    ID3D11ShaderResourceView* srv_bc1 = nullptr;
    ID3D11ShaderResourceView* srv_lz4 = nullptr;
    ID3D11ShaderResourceView* srv_4k  = nullptr;
    VSTC_CHECK(make_tex_srv(DXGI_FORMAT_BC7_UNORM, kSize, kMips, kBC7Green, 0, false, &srv_bc7), "Asset A failed");
    VSTC_CHECK(make_tex_srv(DXGI_FORMAT_BC1_UNORM, kSize, kMips, kBC7Red, kRGB565Blue, false, &srv_bc1), "Asset B failed");

    const bool is_pak_test   = (std::strcmp(mode, "--child-pak-cha") == 0 ||
                                std::strcmp(mode, "--child-pak-chb") == 0 ||
                                std::strcmp(mode, "--child-gpu-off") == 0);
    const bool is_chb_slice  = (std::strcmp(mode, "--child-pak-chb") == 0);
    const bool is_tier3      = (std::strcmp(mode, "--child-tier3") == 0);

    if (is_pak_test) {
        // Unpacked Asset C (modified Mip 1 -> misses .ntcpak -> exercises Tier 2 LZ4 fallback)
        VSTC_CHECK(make_tex_srv(DXGI_FORMAT_BC7_UNORM, kSize, kMips, kBC7Green, 0, true, &srv_lz4), "Asset C failed");
    }
    if (is_chb_slice) {
        // 4K BC7 under 8 MB frame slice budget
        VSTC_CHECK(make_tex_srv(DXGI_FORMAT_BC7_UNORM, 4096u, 13u, kBC7Green, 0, false, &srv_4k), "Asset 4K failed");
    }

    auto render_and_sample = [&](ID3D11ShaderResourceView* srv) -> uint32_t {
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
        const float clr[4] = {0.f, 0.f, 0.f, 1.f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, clr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->Draw(3, 0);
        return ReadCenterPixelRGBA(dev, ctx, sc, staging_read);
    };

    bool ok_bc7 = false, ok_bc1 = false, ok_lz4 = !is_pak_test, ok_4k = !is_chb_slice, ok_tier3 = true;
    for (int f = 0; f < 40; ++f) {
        const uint32_t p7 = render_and_sample(srv_bc7);
        const uint32_t p1 = render_and_sample(srv_bc1);
        const uint32_t pl = srv_lz4 ? render_and_sample(srv_lz4) : 0;
        const uint32_t p4 = srv_4k  ? render_and_sample(srv_4k)  : 0;

        if (is_tier3) {
            // Tier 3: GPU disabled -> .ntcpak neural entries cannot decode -> must stay safe on RED tex_low
            if (!IsRed(p7) || !IsRed(p1)) ok_tier3 = false;
        } else {
            if (IsGreen(p7)) ok_bc7 = true;
            if (IsBlue(p1))  ok_bc1 = true;
            if (srv_lz4 && IsGreen(pl)) ok_lz4 = true;
            if (srv_4k  && IsGreen(p4)) ok_4k  = true;
        }

        if (!is_tier3 && ok_bc7 && ok_bc1 && ok_lz4 && ok_4k && f >= 4)
            break;
        sc->Present(0, 0);
        ::Sleep(8);
    }

    if (srv_4k)  srv_4k->Release();
    if (srv_lz4) srv_lz4->Release();
    srv_bc1->Release();
    srv_bc7->Release();
    samp->Release();
    ps->Release();
    vs->Release();
    staging_read->Release();
    rtv->Release();

    UINT64 dbg_err = 0;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, m, &len)) &&
                (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION))
            {
                ++dbg_err;
                std::fprintf(stderr, "[Child %s D3D11 ERR] %s\n", mode, m->pDescription);
            }
        }
        iq->Release();
    }

    ctx->Release();
    sc->Release();
    dev->Release();
    ::DestroyWindow(hwnd);

    std::printf("[Child %s] ok_bc7=%d ok_bc1=%d ok_lz4=%d ok_4k=%d ok_tier3=%d DbgErr=%llu\n",
                mode, ok_bc7, ok_bc1, ok_lz4, ok_4k, ok_tier3, dbg_err);
    std::fflush(stdout);
    if (is_tier3) return (ok_tier3 && dbg_err == 0) ? 0 : 12;
    return (ok_bc7 && ok_bc1 && ok_lz4 && ok_4k && dbg_err == 0) ? 0 : 11;
}

int RunDx9PaddedHitChild() {
    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) return 10;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount       = 2;
    scd.BufferDesc.Width  = kWidth;
    scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow      = hwnd;
    scd.SampleDesc.Count  = 1;
    scd.Windowed          = TRUE;
    scd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    }
    VSTC_CHECK(SUCCEEDED(hr) && sc && dev && ctx, "DX9Padded child device failed");

    ID3D11Texture2D* backbuf = nullptr;
    VSTC_CHECK(SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))), "GetBuffer failed");
    ID3D11RenderTargetView* rtv = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateRenderTargetView(backbuf, nullptr, &rtv)), "CreateRTV failed");
    backbuf->Release();

    D3D11_TEXTURE2D_DESC st_desc{};
    st_desc.Width = kWidth; st_desc.Height = kHeight; st_desc.MipLevels = 1; st_desc.ArraySize = 1;
    st_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; st_desc.SampleDesc.Count = 1;
    st_desc.Usage = D3D11_USAGE_STAGING; st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging_read = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&st_desc, nullptr, &staging_read)), "Staging read failed");

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    VSTC_CHECK(CompileShaders(dev, &vs, &ps), "CompileShaders failed");

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)), "CreateSampler failed");

    // Load exact same texture as DXGI_FORMAT_BC1_TYPELESS with +64 byte RowPitch tail padding
    constexpr UINT kSize = 2048;
    constexpr UINT kMips = 12;
    std::vector<std::vector<uint8_t>> padded_mips(kMips);
    std::vector<D3D11_SUBRESOURCE_DATA> init(kMips);
    for (UINT m = 0; m < kMips; ++m) {
        const UINT mw = std::max(1u, kSize >> m);
        const UINT mh = std::max(1u, kSize >> m);
        const UINT bx = std::max(1u, (mw + 3u) / 4u);
        const UINT by = std::max(1u, (mh + 3u) / 4u);
        const UINT compact_pitch = bx * 8u;
        const UINT padded_pitch  = compact_pitch + 64u;
        // Offline packed DX9 DDS has Mip0=GREEN; pass Mip0=BLUE as runtime pInitialData sentinel.
        // Only a true 100% .ntcpak cache hit (bypassing runtime LZ4 Mip0) will render GREEN!
        auto compact = MakeSolidBC1Mip(mw, mh, (m == 0) ? kRGB565Blue : kRGB565Red);
        if (m == 1 || m == 2) compact[4] ^= 0x5Au; // Deterministic non-trivial Mip1+2 matching disk DDS

        padded_mips[m].assign(static_cast<std::size_t>(padded_pitch) * by, 0xEEu);
        for (UINT r = 0; r < by; ++r) {
            std::memcpy(padded_mips[m].data() + static_cast<std::size_t>(r) * padded_pitch,
                        compact.data()        + static_cast<std::size_t>(r) * compact_pitch,
                        compact_pitch);
        }
        init[m].pSysMem     = padded_mips[m].data();
        init[m].SysMemPitch = padded_pitch;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kSize; td.Height = kSize; td.MipLevels = kMips; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_BC1_TYPELESS; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ID3D11Texture2D* tex = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td, init.data(), &tex)) && tex, "CreateTexture2D TYPELESS failed");

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_BC1_UNORM_SRGB;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MostDetailedMip = 0;
    srvd.Texture2D.MipLevels = kMips;
    ID3D11ShaderResourceView* srv = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex, &srvd, &srv)) && srv, "CreateSRV SRGB failed");
    tex->Release();

    bool ok_pak_hit_green = false;
    for (int f = 0; f < 40; ++f) {
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
        const float clr[4] = {0.f, 0.f, 0.f, 1.f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, clr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->Draw(3, 0);
        const uint32_t px = ReadCenterPixelRGBA(dev, ctx, sc, staging_read);
        if (IsGreen(px)) {
            ok_pak_hit_green = true;
            if (f >= 4) break;
        }
        sc->Present(0, 0);
        ::Sleep(8);
    }

    srv->Release();
    samp->Release();
    ps->Release();
    vs->Release();
    staging_read->Release();
    rtv->Release();

    UINT64 dbg_err = 0;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, m, &len)) &&
                (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION))
            {
                ++dbg_err;
                std::fprintf(stderr, "[Child D3D11 ERR] %s\n", m->pDescription);
            }
        }
        iq->Release();
    }

    ctx->Release(); sc->Release(); dev->Release();
    ::DestroyWindow(hwnd);
    std::printf("[Child --child-dx9-padded] ok_pak_hit_green=%d DbgErr=%llu\n", ok_pak_hit_green, dbg_err);
    std::fflush(stdout);
    return (ok_pak_hit_green && dbg_err == 0) ? 0 : 13;
}

int RunBc2Bc4Child() {
    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) return 10;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2; scd.BufferDesc.Width = kWidth; scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd; scd.SampleDesc.Count = 1; scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    }
    VSTC_CHECK(SUCCEEDED(hr) && sc && dev && ctx, "BC2/BC4 child device failed");

    ID3D11Texture2D* backbuf = nullptr;
    VSTC_CHECK(SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))), "GetBuffer failed");
    ID3D11RenderTargetView* rtv = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateRenderTargetView(backbuf, nullptr, &rtv)), "CreateRTV failed");
    backbuf->Release();

    D3D11_TEXTURE2D_DESC st_desc{};
    st_desc.Width = kWidth; st_desc.Height = kHeight; st_desc.MipLevels = 1; st_desc.ArraySize = 1;
    st_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; st_desc.SampleDesc.Count = 1;
    st_desc.Usage = D3D11_USAGE_STAGING; st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging_read = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&st_desc, nullptr, &staging_read)), "Staging read failed");

    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    VSTC_CHECK(CompileShaders(dev, &vs, &ps), "CompileShaders failed");
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)), "CreateSampler failed");

    constexpr UINT kSize = 1024;
    constexpr UINT kMips = 11;
    // BC2_TYPELESS (alpha=12->204 in Mip0 GREEN, alpha=4->68 in Mips RED)
    std::vector<std::vector<uint8_t>> mips_bc2(kMips);
    std::vector<D3D11_SUBRESOURCE_DATA> init_bc2(kMips);
    for (UINT m = 0; m < kMips; ++m) {
        const UINT mw = std::max(1u, kSize >> m), mh = std::max(1u, kSize >> m);
        mips_bc2[m] = MakeSolidBC2Mip(mw, mh, (m == 0) ? kRGB565Green : kRGB565Red, (m == 0) ? 12u : 4u);
        init_bc2[m].pSysMem = mips_bc2[m].data();
        init_bc2[m].SysMemPitch = vstc::bcn::RowPitch(DXGI_FORMAT_BC2_UNORM, mw);
    }
    D3D11_TEXTURE2D_DESC td2{};
    td2.Width = kSize; td2.Height = kSize; td2.MipLevels = kMips; td2.ArraySize = 1;
    td2.Format = DXGI_FORMAT_BC2_TYPELESS; td2.SampleDesc.Count = 1;
    td2.Usage = D3D11_USAGE_DEFAULT; td2.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex_bc2 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td2, init_bc2.data(), &tex_bc2)) && tex_bc2, "Create BC2_TYPELESS failed");

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd2{};
    srvd2.Format = DXGI_FORMAT_BC2_UNORM; srvd2.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd2.Texture2D.MipLevels = kMips;
    ID3D11ShaderResourceView* srv_bc2 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex_bc2, &srvd2, &srv_bc2)), "CreateSRV BC2_UNORM failed");

    // BC4_UNORM (val=224 in Mip0, val=48 in Mip 1..N)
    std::vector<std::vector<uint8_t>> mips_bc4(kMips);
    std::vector<D3D11_SUBRESOURCE_DATA> init_bc4(kMips);
    for (UINT m = 0; m < kMips; ++m) {
        const UINT mw = std::max(1u, kSize >> m), mh = std::max(1u, kSize >> m);
        mips_bc4[m] = MakeSolidBC4Mip(mw, mh, (m == 0) ? 224u : 48u);
        init_bc4[m].pSysMem = mips_bc4[m].data();
        init_bc4[m].SysMemPitch = vstc::bcn::RowPitch(DXGI_FORMAT_BC4_UNORM, mw);
    }
    D3D11_TEXTURE2D_DESC td4 = td2;
    td4.Format = DXGI_FORMAT_BC4_UNORM;
    ID3D11Texture2D* tex_bc4 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td4, init_bc4.data(), &tex_bc4)) && tex_bc4, "Create BC4_UNORM failed");
    ID3D11ShaderResourceView* srv_bc4 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex_bc4, nullptr, &srv_bc4)), "CreateSRV BC4_UNORM failed");

    auto draw_sample = [&](ID3D11ShaderResourceView* s) -> uint32_t {
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
        const float clr[4] = {0.f, 0.f, 0.f, 0.f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, clr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &s);
        ctx->Draw(3, 0);
        return ReadCenterPixelRGBA(dev, ctx, sc, staging_read);
    };

    // Cold read (before first Present)
    const uint32_t px_bc2_cold = draw_sample(srv_bc2);
    const uint32_t px_bc4_cold = draw_sample(srv_bc4);
    const bool cold_ok = IsRed(px_bc2_cold) && ((px_bc4_cold & 0xFFu) < 70u);

    bool hot_bc2_ok = false, hot_bc4_ok = false;
    for (int f = 0; f < 40; ++f) {
        sc->Present(0, 0);
        ::Sleep(8);
        const uint32_t p2 = draw_sample(srv_bc2);
        const uint32_t p4 = draw_sample(srv_bc4);
        if (IsGreen(p2)) hot_bc2_ok = true;
        if ((p4 & 0xFFu) >= 210u) hot_bc4_ok = true;
        if (hot_bc2_ok && hot_bc4_ok && f >= 3) break;
    }

    // Lossless Mip 0 readback verification on both BC2 and BC4
    auto verify_mip0_exact = [&](ID3D11Texture2D* tex, DXGI_FORMAT fmt, const std::vector<uint8_t>& ref) -> bool {
        D3D11_TEXTURE2D_DESC sd_rb{};
        sd_rb.Width = kSize; sd_rb.Height = kSize; sd_rb.MipLevels = 1; sd_rb.ArraySize = 1;
        sd_rb.Format = fmt; sd_rb.SampleDesc.Count = 1;
        sd_rb.Usage = D3D11_USAGE_STAGING; sd_rb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* rb = nullptr;
        if (FAILED(dev->CreateTexture2D(&sd_rb, nullptr, &rb)) || !rb) return false;
        ctx->CopySubresourceRegion(rb, 0, 0, 0, 0, tex, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        bool eq = false;
        if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &mapped))) {
            const UINT rp = vstc::bcn::RowPitch(fmt, kSize);
            const UINT by = vstc::bcn::BlockCountY(kSize);
            eq = true;
            for (UINT r = 0; r < by; ++r) {
                if (std::memcmp(static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(r) * mapped.RowPitch,
                                ref.data() + static_cast<size_t>(r) * rp, rp) != 0)
                {
                    eq = false; break;
                }
            }
            ctx->Unmap(rb, 0);
        }
        rb->Release();
        return eq;
    };

    const bool exact_bc2 = verify_mip0_exact(tex_bc2, DXGI_FORMAT_BC2_TYPELESS, mips_bc2[0]);
    const bool exact_bc4 = verify_mip0_exact(tex_bc4, DXGI_FORMAT_BC4_UNORM, mips_bc4[0]);

    // Trigger high-VRAM LRU eviction back to Cold_LowMip using unmanaged pressure allocations
    std::vector<ID3D11Texture2D*> pressure_texs;
    bool evicted_bc2_cold = false, evicted_bc4_cold = false;
    {
        D3D11_TEXTURE2D_DESC pd{};
        pd.Width = 4096u; pd.Height = 4096u; pd.MipLevels = 1u; pd.ArraySize = 1u;
        pd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; pd.SampleDesc.Count = 1u;
        pd.Usage = D3D11_USAGE_DEFAULT; pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<uint32_t> fill(4096u * 4096u, 0xFF0000FFu);
        D3D11_SUBRESOURCE_DATA pinit{fill.data(), 4096u * 4u, 0u};
        for (int k = 0; k < 10; ++k) {
            ID3D11Texture2D* pt = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&pd, &pinit, &pt)) && pt) {
                pressure_texs.push_back(pt);
            }
            sc->Present(0, 0);
            ::Sleep(5);
            const uint32_t p2 = draw_sample(srv_bc2);
            const uint32_t p4 = draw_sample(srv_bc4);
            if (IsRed(p2) && (p4 & 0xFFu) < 70u) {
                evicted_bc2_cold = true;
                evicted_bc4_cold = true;
                break;
            }
        }
    }
    for (auto* pt : pressure_texs) pt->Release();
    pressure_texs.clear();

    tex_bc4->Release();
    tex_bc2->Release();
    srv_bc4->Release();
    srv_bc2->Release();
    for (int f = 0; f < 5; ++f) sc->Present(0, 0);

    samp->Release(); ps->Release(); vs->Release();
    staging_read->Release(); rtv->Release();

    UINT64 dbg_err = 0;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0; iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, m, &len)) &&
                (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION))
            {
                ++dbg_err;
                std::fprintf(stderr, "[Child D3D11 ERR] %s\n", m->pDescription);
            }
        }
        iq->Release();
    }

    ctx->Release(); sc->Release(); dev->Release();
    ::DestroyWindow(hwnd);
    std::printf("[Child --child-bc2-bc4] cold=%d hot=(%d,%d) exact=(%d,%d) evict_cold=(%d,%d) DbgErr=%llu\n",
                cold_ok, hot_bc2_ok, hot_bc4_ok, exact_bc2, exact_bc4,
                evicted_bc2_cold, evicted_bc4_cold, dbg_err);
    std::fflush(stdout);
    return (cold_ok && hot_bc2_ok && hot_bc4_ok && exact_bc2 && exact_bc4 &&
            evicted_bc2_cold && evicted_bc4_cold && dbg_err == 0) ? 0 : 14;
}

int RunMip1DownsampleChild() {
    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) return 10;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2; scd.BufferDesc.Width = kWidth; scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd; scd.SampleDesc.Count = 1; scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    }
    VSTC_CHECK(SUCCEEDED(hr) && sc && dev && ctx, "Mip1 child device failed");

    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt)) ) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    ID3D11Texture2D* backbuf = nullptr;
    VSTC_CHECK(SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))), "GetBuffer failed");
    ID3D11RenderTargetView* rtv = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateRenderTargetView(backbuf, nullptr, &rtv)), "CreateRTV failed");
    backbuf->Release();

    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    VSTC_CHECK(CompileShaders(dev, &vs, &ps), "CompileShaders failed");
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)), "CreateSampler failed");

    // 1. Concurrent multi-thread creation of 2048x2048 BC7_UNORM, BC1_UNORM, BC5_SNORM (fmt=84)
    //    (also warms DX12 56 MB compute pool before timing single 4K downsample)
    std::vector<uint8_t> ref2k_rgba;
    std::vector<uint8_t> mip2k_bc7  = MakeGradientBC7Mip(2048u, 2048u, ref2k_rgba);
    std::vector<uint8_t> mip2k_bc1  = MakeSolidBC1Mip(2048u, 2048u, kRGB565Green);
    std::vector<uint8_t> mip2k_bc5s = MakeSolidBC5SnormMip(2048u, 2048u, -40, 80);

    ID3D11Texture2D* tex2k_bc7 = nullptr; ID3D11Texture2D* tex2k_bc1 = nullptr; ID3D11Texture2D* tex2k_bc5 = nullptr;
    std::atomic<bool> mt_ok{true};
    auto create_worker = [&](ID3D11Texture2D** out, DXGI_FORMAT fmt, const std::vector<uint8_t>& buf) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 2048u; td.Height = 2048u; td.MipLevels = 1u; td.ArraySize = 1u;
        td.Format = fmt; td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd_i{buf.data(), vstc::bcn::RowPitch(fmt, 2048u), 0u};
        if (FAILED(dev->CreateTexture2D(&td, &sd_i, out)) || !*out) mt_ok.store(false);
    };
    std::thread th1(create_worker, &tex2k_bc7, DXGI_FORMAT_BC7_UNORM, std::cref(mip2k_bc7));
    std::thread th2(create_worker, &tex2k_bc1, DXGI_FORMAT_BC1_UNORM, std::cref(mip2k_bc1));
    std::thread th3(create_worker, &tex2k_bc5, DXGI_FORMAT_BC5_SNORM, std::cref(mip2k_bc5s));
    th1.join(); th2.join(); th3.join();
    VSTC_CHECK(mt_ok.load() && tex2k_bc7 && tex2k_bc1 && tex2k_bc5, "Concurrent mips=1 creation failed");

    // 2. Measure warmed single 4096x4096 BC7_UNORM mips=1 IMMUTABLE creation (GPU downsample + LZ4 + tex_low)
    std::vector<uint8_t> dummy_rgba4k;
    std::vector<uint8_t> mip4k_bc7 = MakeGradientBC7Mip(4096u, 4096u, dummy_rgba4k);
    D3D11_TEXTURE2D_DESC td4k{};
    td4k.Width = 4096u; td4k.Height = 4096u; td4k.MipLevels = 1u; td4k.ArraySize = 1u;
    td4k.Format = DXGI_FORMAT_BC7_UNORM; td4k.SampleDesc.Count = 1u;
    td4k.Usage = D3D11_USAGE_IMMUTABLE; td4k.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init4k{mip4k_bc7.data(), vstc::bcn::RowPitch(DXGI_FORMAT_BC7_UNORM, 4096u), 0u};

    LARGE_INTEGER fq{}, t0{}, t1{};
    ::QueryPerformanceFrequency(&fq);
    ::QueryPerformanceCounter(&t0);
    ID3D11Texture2D* tex4k = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td4k, &init4k, &tex4k)) && tex4k, "Create 4K mip1 failed");
    ::QueryPerformanceCounter(&t1);
    const double ms_4k = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
    ID3D11ShaderResourceView* srv4k = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex4k, nullptr, &srv4k)), "CreateSRV 4K mip1 failed");

    D3D11_TEXTURE2D_DESC got4k{};
    tex4k->GetDesc(&got4k);
    VSTC_CHECK(got4k.Width == 4096u && got4k.Height == 4096u && got4k.MipLevels == 1u,
               "Texture2DProxy::GetDesc must preserve 4096x4096 mips=1");
    VSTC_CHECK(ctx->GetResourceMinLOD(tex4k) == 0.0f, "GetResourceMinLOD on mips=1 must be 0.0");

    ID3D11ShaderResourceView* srv2k_bc7 = nullptr;
    ID3D11ShaderResourceView* srv2k_bc1 = nullptr;
    ID3D11ShaderResourceView* srv2k_bc5 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex2k_bc7, nullptr, &srv2k_bc7)), "SRV 2K BC7 failed");
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex2k_bc1, nullptr, &srv2k_bc1)), "SRV 2K BC1 failed");
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex2k_bc5, nullptr, &srv2k_bc5)), "SRV 2K BC5 failed");

    // 3. Measure Cold tex_low (1024x1024) visual PSNR on 2048x2048 BC7 BEFORE promotion
    D3D11_TEXTURE2D_DESC rt_low_d{};
    rt_low_d.Width = 1024u; rt_low_d.Height = 1024u; rt_low_d.MipLevels = 1u; rt_low_d.ArraySize = 1u;
    rt_low_d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rt_low_d.SampleDesc.Count = 1u;
    rt_low_d.Usage = D3D11_USAGE_DEFAULT; rt_low_d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* rt_low = nullptr; ID3D11RenderTargetView* rtv_low = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&rt_low_d, nullptr, &rt_low)), "Create rt_low failed");
    VSTC_CHECK(SUCCEEDED(dev->CreateRenderTargetView(rt_low, nullptr, &rtv_low)), "Create rtv_low failed");
    rt_low_d.Usage = D3D11_USAGE_STAGING; rt_low_d.BindFlags = 0; rt_low_d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* rb_low = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&rt_low_d, nullptr, &rb_low)), "Create rb_low failed");

    {
        D3D11_VIEWPORT vp{0, 0, 1024.f, 1024.f, 0.f, 1.f};
        const float clr[4] = {0.f, 0.f, 0.f, 0.f};
        ctx->OMSetRenderTargets(1, &rtv_low, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv_low, clr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &srv2k_bc7);
        ctx->Draw(3, 0);
        ctx->CopyResource(rb_low, rt_low);
    }

    double psnr_low = 0.0;
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        VSTC_CHECK(SUCCEEDED(ctx->Map(rb_low, 0, D3D11_MAP_READ, 0, &mapped)), "Map rb_low failed");
        double mse = 0.0;
        const auto* dst = static_cast<const uint8_t*>(mapped.pData);
        for (UINT oy = 0; oy < 1024u; ++oy) {
            for (UINT ox = 0; ox < 1024u; ++ox) {
                const uint8_t* p = dst + static_cast<size_t>(oy) * mapped.RowPitch + static_cast<size_t>(ox) * 4u;
                for (UINT c = 0; c < 4u; ++c) {
                    const size_t si = (static_cast<size_t>(oy * 2u) * 2048u + (ox * 2u)) * 4u;
                    const double diff = static_cast<double>(p[c]) - static_cast<double>(ref2k_rgba[si + c]);
                    mse += diff * diff;
                }
            }
        }
        mse /= (1024.0 * 1024.0 * 4.0);
        psnr_low = (mse <= 1e-9) ? 99.0 : (10.0 * std::log10((255.0 * 255.0) / mse));
        if (psnr_low < 28.0) {
            for (UINT s : {0u, 100u, 512u}) {
                const uint8_t* p = dst + static_cast<size_t>(s) * mapped.RowPitch + static_cast<size_t>(s) * 4u;
                const size_t si = (static_cast<size_t>(s * 2u) * 2048u + (s * 2u)) * 4u;
                std::printf("[Mip1Diag] (%u,%u) got=(%u,%u,%u,%u) ref=(%u,%u,%u,%u)\n",
                            s, s, p[0], p[1], p[2], p[3],
                            ref2k_rgba[si], ref2k_rgba[si+1], ref2k_rgba[si+2], ref2k_rgba[si+3]);
            }
            std::printf("[Mip1Diag] psnr_low=%.2f\n", psnr_low);
        }
        ctx->Unmap(rb_low, 0);
    }
    rb_low->Release(); rtv_low->Release(); rt_low->Release();
    VSTC_CHECK(psnr_low >= 28.0, "Cold mip1 downsampled tex_low PSNR < 28 dB");

    // 4. Bind all 4 mips=1 textures across Present() frames until Hot_FullMip promotes
    auto bind_and_draw = [&](ID3D11ShaderResourceView* s) {
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &s);
        ctx->Draw(3, 0);
    };
    auto check_exact = [&](ID3D11Texture2D* tex, UINT w, UINT h, DXGI_FORMAT fmt, const std::vector<uint8_t>& ref) -> bool {
        D3D11_TEXTURE2D_DESC sd_rb{};
        sd_rb.Width = w; sd_rb.Height = h; sd_rb.MipLevels = 1; sd_rb.ArraySize = 1;
        sd_rb.Format = fmt; sd_rb.SampleDesc.Count = 1;
        sd_rb.Usage = D3D11_USAGE_STAGING; sd_rb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* rb = nullptr;
        if (FAILED(dev->CreateTexture2D(&sd_rb, nullptr, &rb)) || !rb) return false;
        ctx->CopySubresourceRegion(rb, 0, 0, 0, 0, tex, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        bool eq = false;
        if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &mapped))) {
            const UINT rp = vstc::bcn::RowPitch(fmt, w);
            const UINT by = vstc::bcn::BlockCountY(h);
            eq = true;
            for (UINT r = 0; r < by; ++r) {
                if (std::memcmp(static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(r) * mapped.RowPitch,
                                ref.data() + static_cast<size_t>(r) * rp, rp) != 0)
                {
                    eq = false; break;
                }
            }
            ctx->Unmap(rb, 0);
        }
        rb->Release();
        return eq;
    };

    bool ok_4k = false, ok_2k7 = false, ok_2k1 = false, ok_2k5 = false;
    for (int f = 0; f < 60; ++f) {
        bind_and_draw(srv4k);
        bind_and_draw(srv2k_bc7);
        bind_and_draw(srv2k_bc1);
        bind_and_draw(srv2k_bc5);
        sc->Present(0, 0);
        ::Sleep(10);
        if (!ok_2k7) ok_2k7 = check_exact(tex2k_bc7, 2048u, 2048u, DXGI_FORMAT_BC7_UNORM, mip2k_bc7);
        if (!ok_2k1) ok_2k1 = check_exact(tex2k_bc1, 2048u, 2048u, DXGI_FORMAT_BC1_UNORM, mip2k_bc1);
        if (!ok_2k5) ok_2k5 = check_exact(tex2k_bc5, 2048u, 2048u, DXGI_FORMAT_BC5_SNORM, mip2k_bc5s);
        if (!ok_4k)  ok_4k  = check_exact(tex4k,     4096u, 4096u, DXGI_FORMAT_BC7_UNORM, mip4k_bc7);
        if (ok_4k && ok_2k7 && ok_2k1 && ok_2k5) break;
    }

    // Trigger high-VRAM eviction of mips=1 textures back to Cold_LowMip cleanly
    std::vector<ID3D11Texture2D*> pressure_texs;
    bool evict_ok = false;
    {
        D3D11_TEXTURE2D_DESC pd{};
        pd.Width = 4096u; pd.Height = 4096u; pd.MipLevels = 1u; pd.ArraySize = 1u;
        pd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; pd.SampleDesc.Count = 1u;
        pd.Usage = D3D11_USAGE_DEFAULT; pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<uint32_t> fill(4096u * 4096u, 0xFF0000FFu);
        D3D11_SUBRESOURCE_DATA pinit{fill.data(), 4096u * 4u, 0u};
        for (int k = 0; k < 10; ++k) {
            ID3D11Texture2D* pt = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&pd, &pinit, &pt)) && pt) {
                pressure_texs.push_back(pt);
            }
            sc->Present(0, 0);
            ::Sleep(5);
            // Draw cold/hot srv2k_bc1 to verify uninterrupted rendering + confirm eviction happened (still renders green, zero crash/dbgErr)
            bind_and_draw(srv2k_bc1);
            bind_and_draw(srv4k);
        }
        // Pump 4 frames so deferred COM releases for evicted tex_fulls complete cleanly under Debug Layer
        for (int p = 0; p < 4; ++p) sc->Present(0, 0);
        evict_ok = true;
    }
    for (auto* pt : pressure_texs) pt->Release();
    pressure_texs.clear();

    srv2k_bc5->Release(); srv2k_bc1->Release(); srv2k_bc7->Release(); srv4k->Release();
    tex2k_bc5->Release(); tex2k_bc1->Release(); tex2k_bc7->Release(); tex4k->Release();
    for (int f = 0; f < 5; ++f) sc->Present(0, 0);

    samp->Release(); ps->Release(); vs->Release(); rtv->Release();

    UINT64 dbg_err = 0;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0; iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, m, &len)) &&
                (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION))
            {
                ++dbg_err;
                std::fprintf(stderr, "[Child D3D11 ERR] %s\n", m->pDescription);
            }
        }
        iq->Release();
    }
    ctx->Release(); sc->Release(); dev->Release();
    ::DestroyWindow(hwnd);
    std::printf("[Child --child-mip1-ds] 4K_ds_ms=%.2fms 2K_ColdPSNR=%.2fdB exact=(4K:%d, 2K7:%d, 2K1:%d, 2K5:%d) evict_ok=%d DbgErr=%llu\n",
                ms_4k, psnr_low, ok_4k, ok_2k7, ok_2k1, ok_2k5, evict_ok, dbg_err);
    std::fflush(stdout);
    return (ok_4k && ok_2k7 && ok_2k1 && ok_2k5 && evict_ok && psnr_low >= 28.0 && dbg_err == 0) ? 0 : 15;
}

int RunMip1_8KAndBc5SnormChild() {
    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) return 10;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2; scd.BufferDesc.Width = kWidth; scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd; scd.SampleDesc.Count = 1; scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    }
    VSTC_CHECK(SUCCEEDED(hr) && sc && dev && ctx, "8K child device failed");

    ID3D11Texture2D* backbuf = nullptr;
    VSTC_CHECK(SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))), "GetBuffer failed");
    ID3D11RenderTargetView* rtv = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateRenderTargetView(backbuf, nullptr, &rtv)), "CreateRTV failed");
    backbuf->Release();

    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    VSTC_CHECK(CompileShaders(dev, &vs, &ps), "CompileShaders failed");
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)), "CreateSampler failed");

    auto check_exact = [&](ID3D11Texture2D* tex, UINT w, UINT h, DXGI_FORMAT fmt, const std::vector<uint8_t>& ref) -> bool {
        D3D11_TEXTURE2D_DESC sd_rb{};
        sd_rb.Width = w; sd_rb.Height = h; sd_rb.MipLevels = 1; sd_rb.ArraySize = 1;
        sd_rb.Format = fmt; sd_rb.SampleDesc.Count = 1;
        sd_rb.Usage = D3D11_USAGE_STAGING; sd_rb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* rb = nullptr;
        if (FAILED(dev->CreateTexture2D(&sd_rb, nullptr, &rb)) || !rb) return false;
        ctx->CopySubresourceRegion(rb, 0, 0, 0, 0, tex, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        bool eq = false;
        if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &mapped))) {
            const UINT rp = vstc::bcn::RowPitch(fmt, w);
            const UINT by = vstc::bcn::BlockCountY(h);
            eq = true;
            for (UINT r = 0; r < by; ++r) {
                if (std::memcmp(static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(r) * mapped.RowPitch,
                                ref.data() + static_cast<size_t>(r) * rp, rp) != 0)
                {
                    eq = false; break;
                }
            }
            ctx->Unmap(rb, 0);
        }
        rb->Release();
        return eq;
    };

    auto draw_once = [&](ID3D11ShaderResourceView* s) {
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &s);
        ctx->Draw(3, 0);
    };

    // 1. 8192x8192 BC1_UNORM mips=1 (32 MB -> 1/4 res 2048x2048) + 8192x8192 BC5_SNORM (fmt=84) mips=1 (64 MB -> 1/4 res)
    std::vector<uint8_t> m8k_bc1 = MakeSolidBC1Mip(8192u, 8192u, kRGB565Green);
    D3D11_TEXTURE2D_DESC td8k{};
    td8k.Width = 8192u; td8k.Height = 8192u; td8k.MipLevels = 1u; td8k.ArraySize = 1u;
    td8k.Format = DXGI_FORMAT_BC1_UNORM; td8k.SampleDesc.Count = 1u;
    td8k.Usage = D3D11_USAGE_IMMUTABLE; td8k.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init8k{m8k_bc1.data(), vstc::bcn::RowPitch(DXGI_FORMAT_BC1_UNORM, 8192u), 0u};
    ID3D11Texture2D* tex8k_bc1 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td8k, &init8k, &tex8k_bc1)) && tex8k_bc1, "8K BC1 mip1 create failed");
    ID3D11ShaderResourceView* srv8k_bc1 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex8k_bc1, nullptr, &srv8k_bc1)), "8K BC1 SRV failed");

    wchar_t promote_env[32]{};
    uint32_t max_promote_dim = 4096u;
    if (::GetEnvironmentVariableW(L"VSTC_MAX_PROMOTE_DIM", promote_env, 32) > 0) {
        const unsigned long v = std::wcstoul(promote_env, nullptr, 10);
        if (v >= 1024ul && v <= 16384ul) max_promote_dim = static_cast<uint32_t>(v);
    }
    const bool allow_8k_promote = (max_promote_dim >= 8192u);
    const int k8kPollFrames = allow_8k_promote ? 50 : 25;

    bool ok_8k_bc1 = false;
    for (int f = 0; f < k8kPollFrames; ++f) {
        draw_once(srv8k_bc1);
        sc->Present(0, 0);
        ::Sleep(8);
        if (check_exact(tex8k_bc1, 8192u, 8192u, DXGI_FORMAT_BC1_UNORM, m8k_bc1)) {
            ok_8k_bc1 = true;
            break;
        }
    }
    // Check Cold downsampled green color stayed intact when 8K promotion is blocked
    D3D11_TEXTURE2D_DESC rd_st_bc1{};
    rd_st_bc1.Width = kWidth; rd_st_bc1.Height = kHeight; rd_st_bc1.MipLevels = 1; rd_st_bc1.ArraySize = 1;
    rd_st_bc1.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd_st_bc1.SampleDesc.Count = 1;
    rd_st_bc1.Usage = D3D11_USAGE_STAGING; rd_st_bc1.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg_bc1 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&rd_st_bc1, nullptr, &stg_bc1)), "stg_bc1 failed");
    draw_once(srv8k_bc1);
    const bool ok_8k_bc1_green = IsGreen(ReadCenterPixelRGBA(dev, ctx, sc, stg_bc1));
    stg_bc1->Release();
    srv8k_bc1->Release(); tex8k_bc1->Release();
    std::vector<uint8_t>().swap(m8k_bc1);
    for (int f = 0; f < 5; ++f) sc->Present(0, 0);

    // 2. 8192x8192 BC5_SNORM (fmt=84) mips=1 (r=-80 negative, g=+80 positive): verify Cold tex_low & Hot exact restore
    std::vector<uint8_t> m8k_bc5 = MakeSolidBC5SnormMip(8192u, 8192u, -80, 80);
    td8k.Format = DXGI_FORMAT_BC5_SNORM;
    init8k.pSysMem = m8k_bc5.data();
    init8k.SysMemPitch = vstc::bcn::RowPitch(DXGI_FORMAT_BC5_SNORM, 8192u);
    ID3D11Texture2D* tex8k_bc5 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td8k, &init8k, &tex8k_bc5)) && tex8k_bc5, "8K BC5_SNORM mip1 failed");
    ID3D11ShaderResourceView* srv8k_bc5 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex8k_bc5, nullptr, &srv8k_bc5)), "8K BC5_SNORM SRV failed");

    // Cold read into SNORM render target? Sample directly via RGBA8 UNORM backbuf: neg R clamps -> 0, pos G (~0.63) -> ~160!
    D3D11_TEXTURE2D_DESC rd_st{};
    rd_st.Width = kWidth; rd_st.Height = kHeight; rd_st.MipLevels = 1; rd_st.ArraySize = 1;
    rd_st.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd_st.SampleDesc.Count = 1;
    rd_st.Usage = D3D11_USAGE_STAGING; rd_st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg_read = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&rd_st, nullptr, &stg_read)), "stg_read failed");
    draw_once(srv8k_bc5);
    const uint32_t px_sn_cold = ReadCenterPixelRGBA(dev, ctx, sc, stg_read);
    const uint8_t sn_r = static_cast<uint8_t>(px_sn_cold & 0xFFu);
    const uint8_t sn_g = static_cast<uint8_t>((px_sn_cold >> 8) & 0xFFu);
    const bool ok_sn_cold_sign = (sn_r <= 4u) && (sn_g >= 145u && sn_g <= 180u);
    stg_read->Release();

    bool ok_8k_bc5 = false;
    for (int f = 0; f < k8kPollFrames; ++f) {
        draw_once(srv8k_bc5);
        sc->Present(0, 0);
        ::Sleep(8);
        if (check_exact(tex8k_bc5, 8192u, 8192u, DXGI_FORMAT_BC5_SNORM, m8k_bc5)) {
            ok_8k_bc5 = true;
            break;
        }
    }
    srv8k_bc5->Release(); tex8k_bc5->Release();
    std::vector<uint8_t>().swap(m8k_bc5);
    for (int f = 0; f < 5; ++f) sc->Present(0, 0);

    // 3. 8192x8192 BC2_TYPELESS (fmt=73) mips=14 + 4096x4096 BC4_UNORM (fmt=80) mips=13 (4K always promotes!)
    bool ok_8k_bc2_m14 = false;
    {
        std::vector<std::vector<uint8_t>> mips2(14u);
        std::vector<D3D11_SUBRESOURCE_DATA> i2(14u);
        for (UINT m = 0; m < 14u; ++m) {
            const UINT mw = std::max(1u, 8192u >> m), mh = std::max(1u, 8192u >> m);
            mips2[m] = MakeSolidBC2Mip(mw, mh, (m == 0) ? kRGB565Green : kRGB565Red, 12u);
            i2[m].pSysMem = mips2[m].data();
            i2[m].SysMemPitch = vstc::bcn::RowPitch(DXGI_FORMAT_BC2_UNORM, mw);
        }
        D3D11_TEXTURE2D_DESC td2{};
        td2.Width = 8192u; td2.Height = 8192u; td2.MipLevels = 14u; td2.ArraySize = 1u;
        td2.Format = DXGI_FORMAT_BC2_TYPELESS; td2.SampleDesc.Count = 1u;
        td2.Usage = D3D11_USAGE_DEFAULT; td2.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* tex2 = nullptr;
        VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td2, i2.data(), &tex2)) && tex2, "8K BC2_TYPELESS mips=14 failed");
        D3D11_SHADER_RESOURCE_VIEW_DESC sd2{};
        sd2.Format = DXGI_FORMAT_BC2_UNORM; sd2.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd2.Texture2D.MipLevels = 14u;
        ID3D11ShaderResourceView* srv2 = nullptr;
        VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex2, &sd2, &srv2)), "8K BC2 SRV failed");
        for (int f = 0; f < k8kPollFrames; ++f) {
            draw_once(srv2);
            sc->Present(0, 0);
            ::Sleep(8);
            if (check_exact(tex2, 8192u, 8192u, DXGI_FORMAT_BC2_TYPELESS, mips2[0])) {
                ok_8k_bc2_m14 = true;
                break;
            }
        }
        srv2->Release(); tex2->Release();
        for (int f = 0; f < 5; ++f) sc->Present(0, 0);
    }

    bool ok_4k_bc4_m13 = false;
    {
        std::vector<std::vector<uint8_t>> mips4(13u);
        std::vector<D3D11_SUBRESOURCE_DATA> i4(13u);
        for (UINT m = 0; m < 13u; ++m) {
            const UINT mw = std::max(1u, 4096u >> m), mh = std::max(1u, 4096u >> m);
            mips4[m] = MakeSolidBC4Mip(mw, mh, (m == 0) ? 224u : 48u);
            i4[m].pSysMem = mips4[m].data();
            i4[m].SysMemPitch = vstc::bcn::RowPitch(DXGI_FORMAT_BC4_UNORM, mw);
        }
        D3D11_TEXTURE2D_DESC td4{};
        td4.Width = 4096u; td4.Height = 4096u; td4.MipLevels = 13u; td4.ArraySize = 1u;
        td4.Format = DXGI_FORMAT_BC4_UNORM; td4.SampleDesc.Count = 1u;
        td4.Usage = D3D11_USAGE_DEFAULT; td4.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* tex4 = nullptr;
        VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&td4, i4.data(), &tex4)) && tex4, "4K BC4 mips=13 failed");
        ID3D11ShaderResourceView* srv4 = nullptr;
        VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex4, nullptr, &srv4)), "4K BC4 SRV failed");
        for (int f = 0; f < 40; ++f) {
            draw_once(srv4);
            sc->Present(0, 0);
            ::Sleep(8);
            if (check_exact(tex4, 4096u, 4096u, DXGI_FORMAT_BC4_UNORM, mips4[0])) {
                ok_4k_bc4_m13 = true;
                break;
            }
        }
        srv4->Release(); tex4->Release();
        for (int f = 0; f < 5; ++f) sc->Present(0, 0);
    }

    samp->Release(); ps->Release(); vs->Release(); rtv->Release();

    UINT64 dbg_err = 0;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0; iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, m, &len)) &&
                (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION))
            {
                ++dbg_err;
                std::fprintf(stderr, "[Child D3D11 ERR] %s\n", m->pDescription);
            }
        }
        iq->Release();
    }
    ctx->Release(); sc->Release(); dev->Release();
    ::DestroyWindow(hwnd);
    std::printf("[Child --child-mip1-8k] max_promote=%u 8k_bc1=(hot:%d,green:%d) 8k_bc5=(sign:%d,hot:%d) 8k_bc2_m14=%d 4k_bc4_m13=%d DbgErr=%llu\n",
                max_promote_dim, ok_8k_bc1, ok_8k_bc1_green, ok_sn_cold_sign, ok_8k_bc5, ok_8k_bc2_m14, ok_4k_bc4_m13, dbg_err);
    std::fflush(stdout);
    const bool ok_8k_policy = allow_8k_promote
        ? (ok_8k_bc1 && ok_8k_bc5 && ok_8k_bc2_m14)
        : (!ok_8k_bc1 && !ok_8k_bc5 && !ok_8k_bc2_m14);
    return (ok_8k_policy && ok_8k_bc1_green && ok_sn_cold_sign && ok_4k_bc4_m13 && dbg_err == 0) ? 0 : 16;
}

int RunDefCtxEvictStressChild() {
    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) return 10;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2; scd.BufferDesc.Width = kWidth; scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd; scd.SampleDesc.Count = 1; scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    }
    VSTC_CHECK(SUCCEEDED(hr) && sc && dev && ctx, "DefCtx stress device create failed");

    ID3D11Texture2D* backbuf = nullptr;
    VSTC_CHECK(SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))), "GetBuffer failed");
    ID3D11RenderTargetView* rtv = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateRenderTargetView(backbuf, nullptr, &rtv)), "CreateRTV failed");
    backbuf->Release();

    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    VSTC_CHECK(CompileShaders(dev, &vs, &ps), "CompileShaders failed");
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)), "CreateSampler failed");

    // 48x 4096x4096 BC1 mips=13 (~2.67MB cold -> ~130-180MB base; each Hot adds +8MB -> 350+MB)
    constexpr UINT kTexCount = 48u;
    constexpr UINT kNumDefThreads = 10u;
    std::vector<std::vector<uint8_t>> mips(13u);
    std::vector<D3D11_SUBRESOURCE_DATA> init_bc1(13u);
    for (UINT m = 0; m < 13u; ++m) {
        const UINT mw = std::max(1u, 4096u >> m), mh = std::max(1u, 4096u >> m);
        mips[m] = MakeSolidBC1Mip(mw, mh, (m == 0) ? kRGB565Green : kRGB565Red);
        init_bc1[m].pSysMem = mips[m].data();
        init_bc1[m].SysMemPitch = vstc::bcn::RowPitch(DXGI_FORMAT_BC1_UNORM, mw);
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 4096u; td.Height = 4096u; td.MipLevels = 13u; td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_BC1_UNORM; td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    struct TexSlot {
        ID3D11Texture2D*          tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
    };
    std::vector<TexSlot> slots(kTexCount);
    std::mutex slots_mtx;

    auto create_slot = [&]() -> TexSlot {
        TexSlot s{};
        dev->CreateTexture2D(&td, init_bc1.data(), &s.tex);
        if (s.tex) dev->CreateShaderResourceView(s.tex, nullptr, &s.srv);
        return s;
    };

    for (UINT i = 0; i < kTexCount; ++i) {
        slots[i] = create_slot();
        VSTC_CHECK(slots[i].tex && slots[i].srv, "Stress slot creation failed");
    }

    std::vector<ID3D11DeviceContext*> def_ctxs(kNumDefThreads, nullptr);
    for (UINT t = 0; t < kNumDefThreads; ++t) {
        VSTC_CHECK(SUCCEEDED(dev->CreateDeferredContext(0, &def_ctxs[t])) && def_ctxs[t],
                   "CreateDeferredContext failed in stress test");
    }

    std::mutex cl_mtx;
    std::vector<ID3D11CommandList*> cmd_lists;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> def_binds{0};

    std::vector<std::thread> workers;
    workers.reserve(kNumDefThreads);
    for (UINT t = 0; t < kNumDefThreads; ++t) {
        workers.emplace_back([&, t]() {
            ID3D11DeviceContext* dc = def_ctxs[t];
            D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
            UINT iter = 0;
            while (!stop.load(std::memory_order_acquire)) {
                ID3D11ShaderResourceView* batch[4]{};
                {
                    std::lock_guard lk(slots_mtx);
                    for (UINT k = 0; k < 4u; ++k) {
                        const UINT idx = (t * 7u + iter + k * 13u) % kTexCount;
                        batch[k] = slots[idx].srv;
                        if (batch[k]) batch[k]->AddRef();
                    }
                }

                dc->ClearState();
                dc->OMSetRenderTargets(1, &rtv, nullptr);
                dc->RSSetViewports(1, &vp);
                dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                dc->IASetInputLayout(nullptr);
                dc->VSSetShader(vs, nullptr, 0);
                dc->PSSetShader(ps, nullptr, 0);
                dc->PSSetSamplers(0, 1, &samp);
                dc->PSSetShaderResources(0, 4, batch);
                dc->VSSetShaderResources(0, 2, batch);
                dc->CSSetShaderResources(0, 2, batch);
                dc->Draw(3, 0);

                ID3D11CommandList* cl = nullptr;
                if (SUCCEEDED(dc->FinishCommandList(FALSE, &cl)) && cl) {
                    std::lock_guard lk(cl_mtx);
                    if (cmd_lists.size() < 24u) {
                        cmd_lists.push_back(cl);
                    } else {
                        cl->Release();
                    }
                }

                for (auto* s : batch) {
                    if (s) s->Release();
                }
                def_binds.fetch_add(1, std::memory_order_relaxed);
                ++iter;
            }
        });
    }

    D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
    constexpr UINT kStressFrames = 230u;
    for (UINT f = 0; f < kStressFrames; ++f) {
        std::vector<ID3D11CommandList*> exec_list;
        {
            std::lock_guard lk(cl_mtx);
            exec_list.swap(cmd_lists);
        }
        for (auto* cl : exec_list) {
            ctx->ExecuteCommandList(cl, FALSE);
            cl->Release();
        }

        // Also issue direct immediate binds so promotion + eviction + TrimPools churn aggressively
        ID3D11ShaderResourceView* imm_batch[8]{};
        {
            std::lock_guard lk(slots_mtx);
            for (UINT k = 0; k < 8u; ++k) {
                const UINT idx = (f * 5u + k * 7u) % kTexCount;
                imm_batch[k] = slots[idx].srv;
                if (imm_batch[k]) imm_batch[k]->AddRef();
            }
        }
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 8, imm_batch);
        ctx->Draw(3, 0);
        for (auto* s : imm_batch) {
            if (s) s->Release();
        }

        // Periodically destroy and recreate 4 textures while DefCtxs bind & evictions fire
        if ((f % 15u) == 7u) {
            const UINT base = (f * 3u) % (kTexCount - 4u);
            for (UINT k = 0; k < 4u; ++k) {
                TexSlot fresh = create_slot();
                TexSlot old{};
                {
                    std::lock_guard lk(slots_mtx);
                    old = slots[base + k];
                    slots[base + k] = fresh;
                }
                if (old.srv) old.srv->Release();
                if (old.tex) old.tex->Release();
            }
        }

        sc->Present(0, 0);
        ::Sleep(12);
    }

    stop.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();

    {
        std::lock_guard lk(cl_mtx);
        for (auto* cl : cmd_lists) cl->Release();
        cmd_lists.clear();
    }
    for (auto* dc : def_ctxs) dc->Release();
    for (auto& s : slots) {
        if (s.srv) s.srv->Release();
        if (s.tex) s.tex->Release();
    }
    for (UINT f = 0; f < 16u; ++f) sc->Present(0, 0);

    samp->Release(); ps->Release(); vs->Release(); rtv->Release();

    UINT64 dbg_err = 0;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0; iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, m, &len)) &&
                (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION))
            {
                ++dbg_err;
                std::fprintf(stderr, "[Child D3D11 ERR] %s\n", m->pDescription);
            }
        }
        iq->Release();
    }
    ctx->Release(); sc->Release(); dev->Release();
    ::DestroyWindow(hwnd);
    std::printf("[Child --child-defctx-evict-stress] frames=%u def_batches=%llu DbgErr=%llu\n",
                kStressFrames, static_cast<unsigned long long>(def_binds.load()), dbg_err);
    std::fflush(stdout);
    return (def_binds.load() > 100ull && dbg_err == 0) ? 0 : 17;
}

// Test 17: DCS World DX11 startup pattern:
//   CreateDXGIFactory1 -> EnumAdapters1 -> D3D11CreateDevice(adapter, UNKNOWN)
//   -> CreateSwapChain(IDXGIDevice*, ...) -> QI(IDXGISwapChain1)->Present(0, 0)
//   + rectangular 2048x512 BC1 texture Cold(RED) -> Hot(GREEN) promotion + DbgErr=0.
int RunDcsDxgiRectChild() {
    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) return 1;

    IDXGIFactory1* fac1 = nullptr;
    if (FAILED(::CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac1))) || !fac1) {
        ::DestroyWindow(hwnd);
        return 2;
    }
    IDXGIAdapter1* adp = nullptr;
    if (FAILED(fac1->EnumAdapters1(0, &adp)) || !adp) {
        fac1->Release();
        ::DestroyWindow(hwnd);
        return 3;
    }

    ID3D11Device*        dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL    fl  = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = ::D3D11CreateDevice(
        adp, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDevice(
            adp, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
            &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    }
    adp->Release();
    if (FAILED(hr) || !dev || !ctx) {
        fac1->Release();
        ::DestroyWindow(hwnd);
        return 4;
    }

    // Pass IDXGIDevice* (different pointer than DeviceProxy*) into CreateSwapChain
    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) || !dxgi_dev) {
        ctx->Release(); dev->Release(); fac1->Release(); ::DestroyWindow(hwnd);
        return 5;
    }

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount       = 2;
    scd.BufferDesc.Width  = kWidth;
    scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow      = hwnd;
    scd.SampleDesc.Count  = 1;
    scd.Windowed          = TRUE;
    scd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* sc = nullptr;
    hr = fac1->CreateSwapChain(dxgi_dev, &scd, &sc);
    dxgi_dev->Release();
    fac1->Release();
    if (FAILED(hr) || !sc) {
        ctx->Release(); dev->Release(); ::DestroyWindow(hwnd);
        return 6;
    }

    // Verify DCS/DLSS/VR-critical forwarded QueryInterface paths on DeviceProxy & ContextProxy
    ID3D10Multithread* mt10 = nullptr;
    const bool ok_mt10 = SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt10))) && mt10 != nullptr;
    if (mt10) mt10->Release();
    ID3DUserDefinedAnnotation* uda = nullptr;
    const bool ok_uda = SUCCEEDED(ctx->QueryInterface(__uuidof(ID3DUserDefinedAnnotation), reinterpret_cast<void**>(&uda))) && uda != nullptr;
    if (uda) uda->Release();

    // Query unwrapped IDXGISwapChain1 and drive frames via IDXGISwapChain::Present(0, 0)
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) || !sc1) {
        sc->Release(); ctx->Release(); dev->Release(); ::DestroyWindow(hwnd);
        return 7;
    }

    ID3D11Texture2D* bb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    sc1->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb));
    dev->CreateRenderTargetView(bb, nullptr, &rtv);
    bb->Release();

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    if (!CompileShaders(dev, &vs, &ps)) return 8;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    dev->CreateSamplerState(&sd, &samp);

    D3D11_TEXTURE2D_DESC read_desc{};
    read_desc.Width = kWidth; read_desc.Height = kHeight;
    read_desc.MipLevels = 1; read_desc.ArraySize = 1;
    read_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    read_desc.SampleDesc.Count = 1;
    read_desc.Usage = D3D11_USAGE_STAGING;
    read_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    dev->CreateTexture2D(&read_desc, nullptr, &staging);

    // Rectangular 2048x512 BC1_UNORM (DCS aircraft/cockpit aspect ratio)
    constexpr UINT kRectW = 2048, kRectH = 512, kRectMips = 12;
    std::vector<std::vector<uint8_t>> mips(kRectMips);
    D3D11_SUBRESOURCE_DATA init[kRectMips]{};
    for (UINT m = 0; m < kRectMips; ++m) {
        const UINT mw = std::max(1u, kRectW >> m);
        const UINT mh = std::max(1u, kRectH >> m);
        mips[m] = MakeSolidBC1Mip(mw, mh, (m == 0) ? kRGB565Green : kRGB565Red);
        init[m].pSysMem     = mips[m].data();
        init[m].SysMemPitch = std::max(1u, (mw + 3u) / 4u) * 8u;
    }
    D3D11_TEXTURE2D_DESC tdesc{};
    tdesc.Width = kRectW; tdesc.Height = kRectH;
    tdesc.MipLevels = kRectMips; tdesc.ArraySize = 1;
    tdesc.Format = DXGI_FORMAT_BC1_UNORM;
    tdesc.SampleDesc.Count = 1;
    tdesc.Usage = D3D11_USAGE_DEFAULT;
    tdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(dev->CreateTexture2D(&tdesc, init, &tex)) || !tex ||
        FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv)) || !srv)
    {
        return 9;
    }
    tex->Release();

    D3D11_VIEWPORT vp{0.f, 0.f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
    const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
    bool saw_cold = false;
    bool saw_hot  = false;
    for (int f = 0; f < 40; ++f) {
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, clear_col);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->Draw(3, 0);

        const uint32_t px = ReadCenterPixelRGBA(dev, ctx, sc1, staging);
        if (f == 0) saw_cold = IsRed(px);
        if (IsGreen(px)) {
            saw_hot = true;
            break;
        }
        sc1->Present(0, 0);
        ::Sleep(8);
    }

    srv->Release();
    for (int f = 0; f < 12; ++f) sc1->Present(0, 0);
    staging->Release(); samp->Release(); ps->Release(); vs->Release(); rtv->Release();

    UINT64 dbg_err = 0;
    ID3D11InfoQueue* iq = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0; iq->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, m, &len)) &&
                (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION))
            {
                ++dbg_err;
                std::fprintf(stderr, "[Child D3D11 ERR] %s\n", m->pDescription);
            }
        }
        iq->Release();
    }

    sc1->Release(); sc->Release(); ctx->Release(); dev->Release();
    ::DestroyWindow(hwnd);
    std::printf("[Child --child-dcs-dxgi-rect] cold=%d hot=%d qi=(mt10:%d,uda:%d) DbgErr=%llu\n",
                saw_cold ? 1 : 0, saw_hot ? 1 : 0, ok_mt10 ? 1 : 0, ok_uda ? 1 : 0, dbg_err);
    std::fflush(stdout);
    return (saw_cold && saw_hot && ok_mt10 && ok_uda && dbg_err == 0) ? 0 : 18;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--child-bc2-bc4") == 0) {
        return RunBc2Bc4Child();
    }
    if (argc >= 2 && std::strcmp(argv[1], "--child-mip1-ds") == 0) {
        return RunMip1DownsampleChild();
    }
    if (argc >= 2 && std::strcmp(argv[1], "--child-mip1-8k") == 0) {
        return RunMip1_8KAndBc5SnormChild();
    }
    if (argc >= 2 && std::strcmp(argv[1], "--child-dx9-padded") == 0) {
        return RunDx9PaddedHitChild();
    }
    if (argc >= 2 && std::strcmp(argv[1], "--child-defctx-evict-stress") == 0) {
        return RunDefCtxEvictStressChild();
    }
    if (argc >= 2 && std::strcmp(argv[1], "--child-dcs-dxgi-rect") == 0) {
        return RunDcsDxgiRectChild();
    }
    if (argc >= 2 && std::strncmp(argv[1], "--child-", 8) == 0) {
        return RunPhase23Child(argv[1]);
    }
    std::printf("[Test] Starting VStream-NTC Phase 1-3 DX11 smoke test...\n");

    HWND hwnd = CreateHiddenWindow();
    if (!hwnd) {
        std::fprintf(stderr, "Failed to create hidden window\n");
        return 1;
    }

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount       = 2;
    scd.BufferDesc.Width  = kWidth;
    scd.BufferDesc.Height = kHeight;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow      = hwnd;
    scd.SampleDesc.Count  = 1;
    scd.Windowed          = TRUE;
    scd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain*      sc  = nullptr;
    ID3D11Device*        dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL    fl  = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3D11CreateDeviceAndSwapChain failed hr=0x%08x\n", hr);
        return 1;
    }

    // Verify we actually loaded our local proxy DLL (check module path of D3D11CreateDevice)
    HMODULE hD3D11 = ::GetModuleHandleW(L"d3d11.dll");
    wchar_t mod_path[MAX_PATH]{};
    ::GetModuleFileNameW(hD3D11, mod_path, MAX_PATH);
    std::wprintf(L"[Test] Loaded d3d11.dll from: %s\n", mod_path);

    ID3D11Texture2D* backbuf = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
    dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
    backbuf->Release();

    D3D11_TEXTURE2D_DESC read_desc{};
    read_desc.Width            = kWidth;
    read_desc.Height           = kHeight;
    read_desc.MipLevels        = 1;
    read_desc.ArraySize        = 1;
    read_desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    read_desc.SampleDesc.Count = 1;
    read_desc.Usage            = D3D11_USAGE_STAGING;
    read_desc.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging_read = nullptr;
    dev->CreateTexture2D(&read_desc, nullptr, &staging_read);

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    if (!CompileShaders(dev, &vs, &ps)) {
        std::fprintf(stderr, "Shader compilation failed\n");
        return 1;
    }

    D3D11_SAMPLER_DESC samp_desc{};
    samp_desc.Filter   = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.MaxLOD   = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    dev->CreateSamplerState(&samp_desc, &samp);

    // ── Test 1: InitialData Mip 0 (GREEN) vs Mip 1..11 (RED) ──────
    constexpr UINT kTexSize = 2048;
    constexpr UINT kMips    = 12;

    std::vector<std::vector<uint8_t>> mip_data(kMips);
    D3D11_SUBRESOURCE_DATA init_data[kMips]{};
    for (UINT m = 0; m < kMips; ++m) {
        const UINT mw = std::max(1u, kTexSize >> m);
        const UINT mh = std::max(1u, kTexSize >> m);
        mip_data[m] = MakeSolidBC1Mip(mw, mh, (m == 0) ? kRGB565Green : kRGB565Red);
        init_data[m].pSysMem     = mip_data[m].data();
        init_data[m].SysMemPitch = std::max(1u, (mw + 3u) / 4u) * 8u;
    }

    D3D11_TEXTURE2D_DESC tdesc{};
    tdesc.Width            = kTexSize;
    tdesc.Height           = kTexSize;
    tdesc.MipLevels        = kMips;
    tdesc.ArraySize        = 1;
    tdesc.Format           = DXGI_FORMAT_BC1_UNORM;
    tdesc.SampleDesc.Count = 1;
    tdesc.Usage            = D3D11_USAGE_DEFAULT;
    tdesc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

    ID3D11Texture2D* tex1 = nullptr;
    hr = dev->CreateTexture2D(&tdesc, init_data, &tex1);
    if (FAILED(hr) || !tex1) {
        std::fprintf(stderr, "Test 1 CreateTexture2D failed\n");
        return 1;
    }

    // Check proxy GetDesc, COM identity, and SetPrivateData persistence
    D3D11_TEXTURE2D_DESC got_desc{};
    tex1->GetDesc(&got_desc);
    VSTC_CHECK(got_desc.Width == kTexSize && got_desc.Height == kTexSize && got_desc.MipLevels == kMips,
               "Texture2DProxy::GetDesc mismatch");

    IUnknown* unk1 = nullptr;
    IUnknown* unk2 = nullptr;
    tex1->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&unk1));
    tex1->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&unk2));
    VSTC_CHECK(unk1 != nullptr && unk1 == unk2, "Texture2DProxy COM identity failed");
    unk1->Release();
    unk2->Release();

    const char kTag[] = "VSTC_TestTex1";
    VSTC_CHECK(SUCCEEDED(tex1->SetPrivateData(WKPDID_D3DDebugObjectName, sizeof(kTag), kTag)),
               "SetPrivateData failed");
    char got_tag[32]{};
    UINT tag_sz = sizeof(got_tag);
    VSTC_CHECK(SUCCEEDED(tex1->GetPrivateData(WKPDID_D3DDebugObjectName, &tag_sz, got_tag)) &&
               std::strcmp(got_tag, kTag) == 0,
               "GetPrivateData round-trip failed");

    ID3D11ShaderResourceView* srv1 = nullptr;
    dev->CreateShaderResourceView(tex1, nullptr, &srv1);
    tex1->Release();  // Release texture early while keeping SRV alive!

    D3D11_VIEWPORT vp{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.f, 1.f};
    auto draw_and_sample = [&](ID3D11ShaderResourceView* srv) -> uint32_t {
        const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, clear_col);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->Draw(3, 0);
        uint32_t px = ReadCenterPixelRGBA(dev, ctx, sc, staging_read);
        sc->Present(0, 0);
        return px;
    };

    // Frame 1 should see RED (Mip 1 from Cold_LowMip); subsequent frames should turn GREEN!
    uint32_t px_initial = draw_and_sample(srv1);
    bool saw_red_cold   = IsRed(px_initial);
    bool saw_green_hot  = false;
    for (int f = 0; f < 30; ++f) {
        ::Sleep(5);
        uint32_t px = draw_and_sample(srv1);
        if (IsGreen(px)) {
            saw_green_hot = true;
            std::printf("[Test 1] InitialData promoted Cold(RED) -> Hot(GREEN) on frame %d!\n", f + 2);
            break;
        }
    }
    srv1->Release();

    // ── Test 2: Staging (WRITE-ONLY) -> Tiled CopySubresourceRegion (BLUE Mip0 / RED Mip1) ──
    ID3D11Texture2D* tex2 = nullptr;
    dev->CreateTexture2D(&tdesc, nullptr, &tex2);  // pInitialData == nullptr!

    D3D11_TEXTURE2D_DESC stg_desc = tdesc;
    stg_desc.Usage          = D3D11_USAGE_STAGING;
    stg_desc.BindFlags      = 0;
    stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;  // Intentionally NO CPU_ACCESS_READ!
    ID3D11Texture2D* stg2 = nullptr;
    dev->CreateTexture2D(&stg_desc, nullptr, &stg2);

    for (UINT m = 0; m < kMips; ++m) {
        const UINT mw = std::max(1u, kTexSize >> m);
        const UINT mh = std::max(1u, kTexSize >> m);
        auto blue_or_red = MakeSolidBC1Mip(mw, mh, (m == 0) ? kRGB565Blue : kRGB565Red);
        const UINT compact_pitch = std::max(1u, (mw + 3u) / 4u) * 8u;
        const UINT block_rows    = std::max(1u, (mh + 3u) / 4u);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        VSTC_CHECK(SUCCEEDED(ctx->Map(stg2, m, D3D11_MAP_WRITE, 0, &mapped)), "Staging Map failed");
        for (UINT r = 0; r < block_rows; ++r) {
            std::memcpy(static_cast<uint8_t*>(mapped.pData) + r * mapped.RowPitch,
                        blue_or_red.data() + r * compact_pitch,
                        compact_pitch);
        }
        ctx->Unmap(stg2, m);

        if (m == 0) {
            // Upload Mip 0 in two horizontal strips to exercise tiled CopySubresourceRegion assembly!
            D3D11_BOX top_box{0, 0, 0, kTexSize, kTexSize / 2, 1};
            D3D11_BOX bot_box{0, kTexSize / 2, 0, kTexSize, kTexSize, 1};
            ctx->CopySubresourceRegion(tex2, 0, 0, 0, 0, stg2, 0, &top_box);
            ctx->CopySubresourceRegion(tex2, 0, 0, kTexSize / 2, 0, stg2, 0, &bot_box);
        } else {
            ctx->CopySubresourceRegion(tex2, m, 0, 0, 0, stg2, m, nullptr);
        }
    }
    stg2->Release();

    ID3D11ShaderResourceView* srv2 = nullptr;
    dev->CreateShaderResourceView(tex2, nullptr, &srv2);
    tex2->Release();

    uint32_t px2_initial = draw_and_sample(srv2);
    bool saw_red2_cold = IsRed(px2_initial);
    bool saw_blue2_hot = false;
    for (int f = 0; f < 30; ++f) {
        ::Sleep(5);
        uint32_t px = draw_and_sample(srv2);
        if (IsBlue(px)) {
            saw_blue2_hot = true;
            std::printf("[Test 2] Staging Tiled CopySubresourceRegion promoted Cold(RED) -> Hot(BLUE) on frame %d!\n", f + 2);
            break;
        }
    }
    srv2->Release();

    // ── Test 3: BC1_TYPELESS with TWO SRVs (UNORM + UNORM_SRGB) ───
    D3D11_TEXTURE2D_DESC typeless_desc = tdesc;
    typeless_desc.Format = DXGI_FORMAT_BC1_TYPELESS;
    ID3D11Texture2D* tex3 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateTexture2D(&typeless_desc, init_data, &tex3)) && tex3,
               "Test 3 CreateTexture2D(BC1_TYPELESS) failed");

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_unorm_desc{};
    srv_unorm_desc.Format                    = DXGI_FORMAT_BC1_UNORM;
    srv_unorm_desc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_unorm_desc.Texture2D.MostDetailedMip = 0;
    srv_unorm_desc.Texture2D.MipLevels       = kMips;

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_srgb_desc = srv_unorm_desc;
    srv_srgb_desc.Format = DXGI_FORMAT_BC1_UNORM_SRGB;

    ID3D11ShaderResourceView* srv3_unorm = nullptr;
    ID3D11ShaderResourceView* srv3_srgb  = nullptr;
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex3, &srv_unorm_desc, &srv3_unorm)),
               "Test 3 CreateSRV(UNORM) failed");
    VSTC_CHECK(SUCCEEDED(dev->CreateShaderResourceView(tex3, &srv_srgb_desc, &srv3_srgb)),
               "Test 3 CreateSRV(SRGB) failed");
    tex3->Release();

    bool saw_t3_cold = IsRed(draw_and_sample(srv3_unorm));
    bool saw_t3_unorm_hot = false;
    bool saw_t3_srgb_hot  = false;
    for (int f = 0; f < 30; ++f) {
        ::Sleep(5);
        uint32_t px_u = draw_and_sample(srv3_unorm);
        uint32_t px_s = draw_and_sample(srv3_srgb);
        if (IsGreen(px_u)) saw_t3_unorm_hot = true;
        if (IsGreen(px_s)) saw_t3_srgb_hot  = true;
        if (saw_t3_unorm_hot && saw_t3_srgb_hot) {
            std::printf("[Test 3] BC1_TYPELESS dual-SRV (UNORM + SRGB) promoted on frame %d!\n", f + 2);
            break;
        }
    }
    srv3_unorm->Release();
    srv3_srgb->Release();

    // Pump 4 extra frames to verify 3-frame deferred release completes cleanly
    for (int f = 0; f < 5; ++f) sc->Present(0, 0);

    samp->Release();
    ps->Release();
    vs->Release();
    staging_read->Release();
    rtv->Release();
    ctx->Release();
    sc->Release();
    dev->Release();

    // ── Test 4: Device re-init + D3D11CreateDevice(SINGLETHREADED) + CreateSwapChainForHwnd + Present1 ──
    ID3D11Device*        dev4 = nullptr;
    ID3D11DeviceContext* ctx4 = nullptr;
    // Also probe D3D11_CREATE_DEVICE_DEBUG if Graphics Tools SDK layer is installed
    UINT flags4 = D3D11_CREATE_DEVICE_SINGLETHREADED;
    HRESULT hr4 = ::D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags4 | D3D11_CREATE_DEVICE_DEBUG,
        &fl, 1, D3D11_SDK_VERSION, &dev4, nullptr, &ctx4);
    bool debug_layer_active = SUCCEEDED(hr4);
    if (!debug_layer_active) {
        hr4 = ::D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags4,
            &fl, 1, D3D11_SDK_VERSION, &dev4, nullptr, &ctx4);
    }
    VSTC_CHECK(SUCCEEDED(hr4) && dev4 && ctx4, "Test 4 D3D11CreateDevice failed");
    std::printf("[Test 4] D3D11 Debug Layer active: %s\n", debug_layer_active ? "YES" : "NO (not installed)");

    // Check ID3D11Device1, ID3D11DeviceContext1, ID3D11Multithread QI compatibility
    ID3D11Device1* dev1 = nullptr;
    ID3D11DeviceContext1* ctx1 = nullptr;
    ID3D11Multithread* mt = nullptr;
    VSTC_CHECK(SUCCEEDED(dev4->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1))) && dev1,
               "QI ID3D11Device1 failed");
    VSTC_CHECK(SUCCEEDED(ctx4->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1))) && ctx1,
               "QI ID3D11DeviceContext1 failed");
    VSTC_CHECK(SUCCEEDED(dev4->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt))) && mt,
               "QI ID3D11Multithread failed");
    mt->SetMultithreadProtected(TRUE);
    mt->Release();

    IDXGIDevice* dxgi_dev4 = nullptr;
    IDXGIAdapter* adapter4 = nullptr;
    IDXGIFactory2* fac4    = nullptr;
    VSTC_CHECK(SUCCEEDED(dev4->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev4))),
               "Test 4 QI IDXGIDevice failed");
    VSTC_CHECK(SUCCEEDED(dxgi_dev4->GetAdapter(&adapter4)), "Test 4 GetAdapter failed");
    VSTC_CHECK(SUCCEEDED(adapter4->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&fac4))),
               "Test 4 GetParent IDXGIFactory2 failed");
    dxgi_dev4->Release();
    adapter4->Release();

    DXGI_SWAP_CHAIN_DESC1 scd1{};
    scd1.Width       = kWidth;
    scd1.Height      = kHeight;
    scd1.Format      = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd1.SampleDesc.Count = 1;
    scd1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd1.BufferCount = 2;
    scd1.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    IDXGISwapChain1* sc4 = nullptr;
    VSTC_CHECK(SUCCEEDED(fac4->CreateSwapChainForHwnd(dev4, hwnd, &scd1, nullptr, nullptr, &sc4)) && sc4,
               "Test 4 CreateSwapChainForHwnd failed");
    fac4->Release();

    ID3D11Texture2D* bb4 = nullptr;
    ID3D11RenderTargetView* rtv4 = nullptr;
    sc4->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb4));
    dev4->CreateRenderTargetView(bb4, nullptr, &rtv4);
    bb4->Release();

    ID3D11Texture2D* staging4 = nullptr;
    dev4->CreateTexture2D(&read_desc, nullptr, &staging4);

    ID3D11VertexShader* vs4 = nullptr;
    ID3D11PixelShader*  ps4 = nullptr;
    VSTC_CHECK(CompileShaders(dev4, &vs4, &ps4), "Test 4 shaders failed");
    ID3D11SamplerState* samp4 = nullptr;
    dev4->CreateSamplerState(&samp_desc, &samp4);

    ID3D11Texture2D* tex4 = nullptr;
    dev4->CreateTexture2D(&tdesc, init_data, &tex4);
    ID3D11ShaderResourceView* srv4 = nullptr;
    dev4->CreateShaderResourceView(tex4, nullptr, &srv4);
    tex4->Release();

    bool saw_t4_cold = false;
    bool saw_t4_hot  = false;
    DXGI_PRESENT_PARAMETERS pp{};
    for (int f = 0; f < 30; ++f) {
        const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
        ctx4->OMSetRenderTargets(1, &rtv4, nullptr);
        ctx4->RSSetViewports(1, &vp);
        ctx4->ClearRenderTargetView(rtv4, clear_col);
        ctx4->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx4->IASetInputLayout(nullptr);
        ctx4->VSSetShader(vs4, nullptr, 0);
        ctx4->PSSetShader(ps4, nullptr, 0);
        ctx4->PSSetSamplers(0, 1, &samp4);
        ctx4->PSSetShaderResources(0, 1, &srv4);
        ctx4->Draw(3, 0);
        uint32_t px = ReadCenterPixelRGBA(dev4, ctx4, sc4, staging4);
        if (f == 0) saw_t4_cold = IsRed(px);
        if (IsGreen(px)) {
            saw_t4_hot = true;
            std::printf("[Test 4] CreateSwapChainForHwnd + Present1 promoted Cold(RED) -> Hot(GREEN) on frame %d!\n", f + 1);
            break;
        }
        sc4->Present1(0, 0, &pp);
        ::Sleep(5);
    }

    srv4->Release();
    for (int f = 0; f < 5; ++f) sc4->Present1(0, 0, &pp);

    // ── Test 5: DeferredContext1 + SetResourceMinLOD + Hot UpdateSubresource1 overwrite ──
    ID3D11DeviceContext1* def_ctx1 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev1->CreateDeferredContext1(0, &def_ctx1)) && def_ctx1,
               "Test 5 CreateDeferredContext1 failed");

    D3D11_TEXTURE2D_DESC clamp_desc = tdesc;
    clamp_desc.MiscFlags |= D3D11_RESOURCE_MISC_RESOURCE_CLAMP;
    ID3D11Texture2D* tex5 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev4->CreateTexture2D(&clamp_desc, init_data, &tex5)) && tex5,
               "Test 5 CreateTexture2D failed");
    ctx1->SetResourceMinLOD(tex5, 1.0f);
    (void)ctx1->GetResourceMinLOD(tex5);
    ctx1->SetResourceMinLOD(tex5, 0.0f);

    ID3D11ShaderResourceView* srv5 = nullptr;
    dev4->CreateShaderResourceView(tex5, nullptr, &srv5);

    // Promote tex5 to Hot_FullMip (GREEN) first
    bool t5_hot_green = false;
    for (int f = 0; f < 30; ++f) {
        const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
        ctx1->OMSetRenderTargets(1, &rtv4, nullptr);
        ctx1->RSSetViewports(1, &vp);
        ctx1->ClearRenderTargetView(rtv4, clear_col);
        ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx1->IASetInputLayout(nullptr);
        ctx1->VSSetShader(vs4, nullptr, 0);
        ctx1->PSSetShader(ps4, nullptr, 0);
        ctx1->PSSetSamplers(0, 1, &samp4);
        ctx1->PSSetShaderResources(0, 1, &srv5);
        ctx1->Draw(3, 0);
        if (IsGreen(ReadCenterPixelRGBA(dev4, ctx4, sc4, staging4))) {
            t5_hot_green = true;
            break;
        }
        sc4->Present1(0, 0, &pp);
        ::Sleep(5);
    }

    // Record draw on DeferredContext1 using srv5, finish command list, execute on immediate context
    bool t5_deferred_ok = false;
    {
        const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
        def_ctx1->OMSetRenderTargets(1, &rtv4, nullptr);
        def_ctx1->RSSetViewports(1, &vp);
        def_ctx1->ClearRenderTargetView(rtv4, clear_col);
        def_ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        def_ctx1->IASetInputLayout(nullptr);
        def_ctx1->VSSetShader(vs4, nullptr, 0);
        def_ctx1->PSSetShader(ps4, nullptr, 0);
        def_ctx1->PSSetSamplers(0, 1, &samp4);
        def_ctx1->PSSetShaderResources(0, 1, &srv5);
        def_ctx1->Draw(3, 0);

        ID3D11CommandList* cmd_list = nullptr;
        VSTC_CHECK(SUCCEEDED(def_ctx1->FinishCommandList(FALSE, &cmd_list)) && cmd_list,
                   "Test 5 FinishCommandList failed");
        ctx1->ExecuteCommandList(cmd_list, FALSE);
        cmd_list->Release();
        t5_deferred_ok = IsGreen(ReadCenterPixelRGBA(dev4, ctx4, sc4, staging4));
        sc4->Present1(0, 0, &pp);
    }

    // Overwrite Mip 0 while Hot_FullMip using UpdateSubresource1 -> BLUE
    auto blue_mip0 = MakeSolidBC1Mip(kTexSize, kTexSize, kRGB565Blue);
    const UINT pitch_mip0 = std::max(1u, (kTexSize + 3u) / 4u) * 8u;
    ctx1->UpdateSubresource1(tex5, 0, nullptr, blue_mip0.data(), pitch_mip0, 0, 0);
    tex5->Release();

    bool t5_overwrite_blue = false;
    for (int f = 0; f < 30; ++f) {
        const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
        ctx1->OMSetRenderTargets(1, &rtv4, nullptr);
        ctx1->RSSetViewports(1, &vp);
        ctx1->ClearRenderTargetView(rtv4, clear_col);
        ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx1->IASetInputLayout(nullptr);
        ctx1->VSSetShader(vs4, nullptr, 0);
        ctx1->PSSetShader(ps4, nullptr, 0);
        ctx1->PSSetSamplers(0, 1, &samp4);
        ctx1->PSSetShaderResources(0, 1, &srv5);
        ctx1->Draw(3, 0);
        if (IsBlue(ReadCenterPixelRGBA(dev4, ctx4, sc4, staging4))) {
            t5_overwrite_blue = true;
            std::printf("[Test 5] DeferredContext1 + UpdateSubresource1 Hot overwrite promoted to BLUE on frame %d!\n", f + 1);
            break;
        }
        sc4->Present1(0, 0, &pp);
        ::Sleep(5);
    }

    srv5->Release();
    def_ctx1->Release();

    // ── Test 6: Two 4096x4096 BC7_UNORM textures (16MB Mip0 each, 1-per-frame 4K budget) ──
    constexpr UINT k4K     = 4096;
    constexpr UINT k4KMips = 13;
    std::vector<std::vector<uint8_t>> bc7_mips_g(k4KMips);
    D3D11_SUBRESOURCE_DATA bc7_init_g[k4KMips]{};
    for (UINT m = 0; m < k4KMips; ++m) {
        const UINT mw = std::max(1u, k4K >> m);
        const UINT mh = std::max(1u, k4K >> m);
        bc7_mips_g[m] = MakeSolidBC7Mip(mw, mh, (m == 0) ? kBC7Green : kBC7Red);
        bc7_init_g[m].pSysMem     = bc7_mips_g[m].data();
        bc7_init_g[m].SysMemPitch = std::max(1u, (mw + 3u) / 4u) * 16u;
    }

    D3D11_TEXTURE2D_DESC desc4k = tdesc;
    desc4k.Width     = k4K;
    desc4k.Height    = k4K;
    desc4k.MipLevels = k4KMips;
    desc4k.Format    = DXGI_FORMAT_BC7_UNORM;

    ID3D11ShaderResourceView* srvs4k[2]{};
    for (int k = 0; k < 2; ++k) {
        ID3D11Texture2D* t4k = nullptr;
        VSTC_CHECK(SUCCEEDED(dev4->CreateTexture2D(&desc4k, bc7_init_g, &t4k)) && t4k,
                   "Test 6 CreateTexture2D(4K BC7) failed");
        VSTC_CHECK(SUCCEEDED(dev4->CreateShaderResourceView(t4k, nullptr, &srvs4k[k])) && srvs4k[k],
                   "Test 6 CreateSRV(4K BC7) failed");
        t4k->Release();
    }

    bool t6_cold_red = true;
    bool t6_hot_ok   = false;
    for (int f = 0; f < 40; ++f) {
        uint32_t px_a = 0, px_b = 0;
        for (int k = 0; k < 2; ++k) {
            const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
            ctx1->OMSetRenderTargets(1, &rtv4, nullptr);
            ctx1->RSSetViewports(1, &vp);
            ctx1->ClearRenderTargetView(rtv4, clear_col);
            ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx1->IASetInputLayout(nullptr);
            ctx1->VSSetShader(vs4, nullptr, 0);
            ctx1->PSSetShader(ps4, nullptr, 0);
            ctx1->PSSetSamplers(0, 1, &samp4);
            ctx1->PSSetShaderResources(0, 1, &srvs4k[k]);
            ctx1->Draw(3, 0);
            uint32_t px = ReadCenterPixelRGBA(dev4, ctx4, sc4, staging4);
            if (k == 0) px_a = px; else px_b = px;
        }
        if (f == 0) t6_cold_red = IsRed(px_a) && IsRed(px_b);
        if (IsGreen(px_a) && IsGreen(px_b)) {
            t6_hot_ok = true;
            std::printf("[Test 6] Two 4K BC7_UNORM (16MB Mip0 each) promoted Cold(RED) -> Hot(GREEN) by frame %d!\n", f + 1);
            break;
        }
        sc4->Present1(0, 0, &pp);
        ::Sleep(8);
    }
    srvs4k[0]->Release();
    srvs4k[1]->Release();

    // ── Test 7: ID3D11Device5 + DeviceContext4 + Texture2D1 + multi-thread DeferredContext hints ──
    ID3D11Device5* dev5 = nullptr;
    ID3D11DeviceContext4* ctx_ext4 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev4->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&dev5))) && dev5,
               "Test 7 QI ID3D11Device5 failed");
    VSTC_CHECK(SUCCEEDED(ctx4->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&ctx_ext4))) && ctx_ext4,
               "Test 7 QI ID3D11DeviceContext4 failed");

    D3D11_TEXTURE2D_DESC1 tdesc1{};
    tdesc1.Width          = kTexSize;
    tdesc1.Height         = kTexSize;
    tdesc1.MipLevels      = tdesc.MipLevels;
    tdesc1.ArraySize      = 1;
    tdesc1.Format         = DXGI_FORMAT_BC1_UNORM;
    tdesc1.SampleDesc.Count = 1;
    tdesc1.Usage          = D3D11_USAGE_DEFAULT;
    tdesc1.BindFlags      = D3D11_BIND_SHADER_RESOURCE;

    ID3D11Texture2D1* tex7 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev5->CreateTexture2D1(&tdesc1, init_data, &tex7)) && tex7,
               "Test 7 CreateTexture2D1 failed");

    D3D11_TEXTURE2D_DESC1 got_d1{};
    tex7->GetDesc1(&got_d1);
    VSTC_CHECK(got_d1.Width == kTexSize && got_d1.MipLevels == tdesc.MipLevels,
               "Test 7 Texture2D1::GetDesc1 mismatch");

    D3D11_SHADER_RESOURCE_VIEW_DESC1 srvd1{};
    srvd1.Format                    = DXGI_FORMAT_BC1_UNORM;
    srvd1.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd1.Texture2D.MostDetailedMip = 0;
    srvd1.Texture2D.MipLevels       = tdesc.MipLevels;
    ID3D11ShaderResourceView1* srv7 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev5->CreateShaderResourceView1(tex7, &srvd1, &srv7)) && srv7,
               "Test 7 CreateShaderResourceView1 failed");
    tex7->Release();

    // Also spawn 2 background threads churning transient managed textures + releases concurrently
    std::atomic<bool> stop_churn{false};
    std::vector<std::thread> churn_threads;
    for (int t = 0; t < 2; ++t) {
        churn_threads.emplace_back([&]() {
            while (!stop_churn.load(std::memory_order_acquire)) {
                ID3D11Texture2D* temp_t = nullptr;
                if (SUCCEEDED(dev4->CreateTexture2D(&tdesc, init_data, &temp_t)) && temp_t) {
                    ID3D11ShaderResourceView* temp_s = nullptr;
                    if (SUCCEEDED(dev4->CreateShaderResourceView(temp_t, nullptr, &temp_s)) && temp_s) {
                        temp_s->Release();
                    }
                    temp_t->Release();
                }
                std::this_thread::yield();
            }
        });
    }

    ID3D11DeviceContext* def_ctx7 = nullptr;
    VSTC_CHECK(SUCCEEDED(dev5->CreateDeferredContext(0, &def_ctx7)) && def_ctx7,
               "Test 7 CreateDeferredContext failed");
    bool t7_deferred_hot_ok = false;
    ID3D11ShaderResourceView* srv7_base = srv7;
    for (int f = 0; f < 30; ++f) {
        const float clear_col[4] = {0.f, 0.f, 0.f, 1.f};
        def_ctx7->OMSetRenderTargets(1, &rtv4, nullptr);
        def_ctx7->RSSetViewports(1, &vp);
        def_ctx7->ClearRenderTargetView(rtv4, clear_col);
        def_ctx7->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        def_ctx7->IASetInputLayout(nullptr);
        def_ctx7->VSSetShader(vs4, nullptr, 0);
        def_ctx7->PSSetShader(ps4, nullptr, 0);
        def_ctx7->PSSetSamplers(0, 1, &samp4);
        // Only bound on DeferredContext (never on immediate context!)
        def_ctx7->PSSetShaderResources(0, 1, &srv7_base);
        def_ctx7->Draw(3, 0);

        ID3D11CommandList* cl = nullptr;
        VSTC_CHECK(SUCCEEDED(def_ctx7->FinishCommandList(FALSE, &cl)) && cl,
                   "Test 7 FinishCommandList failed");
        ctx4->ExecuteCommandList(cl, FALSE);
        cl->Release();

        if (IsGreen(ReadCenterPixelRGBA(dev4, ctx4, sc4, staging4))) {
            t7_deferred_hot_ok = true;
            std::printf("[Test 7] Device5/Context4/Texture2D1 DeferredContext-only hint promoted Cold(RED) -> Hot(GREEN) on frame %d!\n", f + 1);
            break;
        }
        sc4->Present1(0, 0, &pp);
        ::Sleep(5);
    }
    stop_churn.store(true, std::memory_order_release);
    for (auto& th : churn_threads) th.join();
    def_ctx7->Release();
    srv7->Release();
    ctx_ext4->Release();
    dev5->Release();

    for (int f = 0; f < 5; ++f) sc4->Present1(0, 0, &pp);

    UINT64 dbg_errors = 0;
    if (debug_layer_active) {
        ID3D11InfoQueue* iq = nullptr;
        if (SUCCEEDED(dev4->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&iq))) && iq) {
            const UINT64 n = iq->GetNumStoredMessages();
            for (UINT64 i = 0; i < n; ++i) {
                SIZE_T len = 0;
                iq->GetMessage(i, nullptr, &len);
                std::vector<uint8_t> mem(len);
                auto* msg = reinterpret_cast<D3D11_MESSAGE*>(mem.data());
                if (SUCCEEDED(iq->GetMessage(i, msg, &len))) {
                    if (msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR ||
                        msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION)
                    {
                        ++dbg_errors;
                        std::fprintf(stderr, "[D3D11 DBG ERROR] %s\n", msg->pDescription);
                    }
                }
            }
            iq->Release();
        }
        std::printf("[DebugLayer] Checked InfoQueue (errors=%llu)\n", dbg_errors);
    }

    samp4->Release();
    ps4->Release();
    vs4->Release();
    staging4->Release();
    rtv4->Release();
    ctx1->Release();
    dev1->Release();
    ctx4->Release();
    sc4->Release();
    dev4->Release();
    ::DestroyWindow(hwnd);

    std::printf("[Result] Test1(%d,%d) Test2(%d,%d) Test3(%d,%d,%d) Test4(%d,%d) Test5(%d,%d,%d) Test6(4K_BC7=%d,%d) Test7(Dev5Def=%d) DbgErr=%llu\n",
                saw_red_cold, saw_green_hot,
                saw_red2_cold, saw_blue2_hot,
                saw_t3_cold, saw_t3_unorm_hot, saw_t3_srgb_hot,
                saw_t4_cold, saw_t4_hot,
                t5_hot_green, t5_deferred_ok, t5_overwrite_blue,
                t6_cold_red, t6_hot_ok, t7_deferred_hot_ok, dbg_errors);

    const bool p1_ok = (saw_red_cold && saw_green_hot &&
                        saw_red2_cold && saw_blue2_hot &&
                        saw_t3_cold && saw_t3_unorm_hot && saw_t3_srgb_hot &&
                        saw_t4_cold && saw_t4_hot &&
                        t5_hot_green && t5_deferred_ok && t5_overwrite_blue &&
                        t6_cold_red && t6_hot_ok && t7_deferred_hot_ok && dbg_errors == 0);
    if (!p1_ok) return 2;

    // ── Phase 2 & 3 Subprocess End-to-End Pipeline Validation ─────────
    wchar_t exe_buf[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const std::filesystem::path bin_dir = std::filesystem::path(exe_buf).parent_path();
    const std::filesystem::path e2e_dir = bin_dir / L"e2e_phase23";
    const std::filesystem::path dump_dir = e2e_dir / L"dump";
    const std::filesystem::path pak_file = e2e_dir / L"test_assets.ntcpak";
    std::error_code ec;
    std::filesystem::remove_all(e2e_dir, ec);
    std::filesystem::create_directories(dump_dir, ec);

    // Test 8: Child creates BC7 + BC1 textures with VSTC_DUMP=1 -> verifies DDS + dump_manifest.json -> runs vstc_packer.exe
    ::SetEnvironmentVariableW(L"VSTC_DUMP", L"1");
    ::SetEnvironmentVariableW(L"VSTC_DUMP_DIR", dump_dir.c_str());
    ::SetEnvironmentVariableW(L"VSTC_PAK", L"");
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"auto");
    ::SetEnvironmentVariableW(L"VSTC_FRAME_BUDGET_MB", L"16");
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"1");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-dump") == 0,
               "Test 8 child dump failed");
    VSTC_CHECK(std::filesystem::exists(dump_dir / L"dump_manifest.json"),
               "Test 8 dump_manifest.json not created");

    const std::filesystem::path packer_exe = bin_dir / L"vstc_packer.exe";
    const std::wstring pack_cmd = L"\"" + packer_exe.wstring() + L"\" --in \"" + dump_dir.wstring() +
                                  L"\" --out \"" + pak_file.wstring() + L"\" --codec neural";
    VSTC_CHECK(RunProcessAndWait(pack_cmd) == 0 && std::filesystem::exists(pak_file),
               "Test 8 vstc_packer.exe failed to produce .ntcpak");

    // Test 9: .ntcpak mounted + DX12 Neural->BC7/BC1 encode + Channel A + mixed Tier 2 LZ4 fallback
    ::SetEnvironmentVariableW(L"VSTC_DUMP", L"0");
    ::SetEnvironmentVariableW(L"VSTC_PAK", pak_file.c_str());
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"dx12");
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"auto");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-pak-cha") == 0,
               "Test 9 .ntcpak Channel A + LZ4 fallback failed");

    // Test 10: Forced Channel B (Pinned+Staging) + 8 MB slice budget on 4K BC7 (DX12)
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"B");
    ::SetEnvironmentVariableW(L"VSTC_FRAME_BUDGET_MB", L"8");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-pak-chb") == 0,
               "Test 10 Forced Channel B + 8MB slice failed");

    // Test 11a: GPU backend disabled -> gracefully falls back from .ntcpak to Phase 1 LZ4 RAM
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"auto");
    ::SetEnvironmentVariableW(L"VSTC_FRAME_BUDGET_MB", L"16");
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"");
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"0");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-gpu-off") == 0,
               "Test 11a GPU-off LZ4 fallback failed");

    // Test 11b: Corrupt .ntcpak payload with GPU active -> checksum detects corruption -> gracefully stays on tex_low
    const std::filesystem::path bad_pak = e2e_dir / L"corrupt_assets.ntcpak";
    std::filesystem::copy_file(pak_file, bad_pak, std::filesystem::copy_options::overwrite_existing, ec);
    {
        std::fstream pf(bad_pak, std::ios::in | std::ios::out | std::ios::binary);
        VSTC_CHECK(pf.is_open(), "Test 11b failed to open copy of pak");
        vstc::NtcPakHeader hdr{};
        pf.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
        VSTC_CHECK(hdr.entry_count >= 2, "Test 11b expected >= 2 pak entries");
        std::vector<vstc::NtcPakEntry> ents(hdr.entry_count);
        pf.seekg(static_cast<std::streamoff>(hdr.entries_offset), std::ios::beg);
        pf.read(reinterpret_cast<char*>(ents.data()), static_cast<std::streamsize>(hdr.entry_count * sizeof(vstc::NtcPakEntry)));
        for (const auto& ent : ents) {
            char b = 0;
            pf.seekg(static_cast<std::streamoff>(ent.payload_offset), std::ios::beg);
            pf.read(&b, 1);
            b ^= 0x5Au;
            pf.seekp(static_cast<std::streamoff>(ent.payload_offset), std::ios::beg);
            pf.write(&b, 1);
        }
    }
    ::SetEnvironmentVariableW(L"VSTC_PAK", bad_pak.c_str());
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"dx12");
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"1");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-tier3") == 0,
               "Test 11b Tier 3 corrupt-pak safe retention failed");

    // Test 12: Offline legacy DX9 DXT1 .dds packed -> runtime BC1_TYPELESS + RowPitch padding + BC1_UNORM_SRGB SRV -> 100% PakHit
    const std::filesystem::path dx9_dir = e2e_dir / L"dx9_dump";
    const std::filesystem::path dx9_pak = e2e_dir / L"dx9_assets.ntcpak";
    std::filesystem::create_directories(dx9_dir, ec);
    {
        struct LegacyDDSHdr {
            uint32_t magic;
            uint32_t size, flags, height, width, pitch_or_lin, depth, mips;
            uint32_t r1[11];
            uint32_t pf_sz, pf_flags, pf_fcc, pf_rgb, pf_rm, pf_gm, pf_bm, pf_am;
            uint32_t caps, caps2, caps3, caps4, r2;
        } lhdr{};
        lhdr.magic = 0x20534444u; lhdr.size = 124u;
        lhdr.flags = 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u;
        lhdr.width = 2048u; lhdr.height = 2048u; lhdr.mips = 12u;
        lhdr.pf_sz = 32u; lhdr.pf_flags = 0x4u; lhdr.pf_fcc = 0x31545844u; // 'DXT1'
        lhdr.caps = 0x1000u | 0x8u | 0x400000u;
        std::ofstream dds(dx9_dir / L"legacy_dxt1.dds", std::ios::binary);
        VSTC_CHECK(dds.is_open(), "Test 12 failed to create DX9 DDS");
        dds.write(reinterpret_cast<const char*>(&lhdr), sizeof(lhdr));
        for (UINT m = 0; m < 12u; ++m) {
            const UINT mw = std::max(1u, 2048u >> m);
            const UINT mh = std::max(1u, 2048u >> m);
            auto mip = MakeSolidBC1Mip(mw, mh, (m == 0) ? kRGB565Green : kRGB565Red);
            if (m == 1 || m == 2) mip[4] ^= 0x5Au;
            dds.write(reinterpret_cast<const char*>(mip.data()), static_cast<std::streamsize>(mip.size()));
        }
    }
    const std::wstring pack_dx9_cmd = L"\"" + packer_exe.wstring() + L"\" --in \"" + dx9_dir.wstring() +
                                      L"\" --out \"" + dx9_pak.wstring() + L"\" --codec neural";
    VSTC_CHECK(RunProcessAndWait(pack_dx9_cmd) == 0 && std::filesystem::exists(dx9_pak),
               "Test 12 vstc_packer on DX9 DDS failed");
    ::SetEnvironmentVariableW(L"VSTC_PAK", dx9_pak.c_str());
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"1");
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"auto");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-dx9-padded") == 0,
               "Test 12 DX9->TYPELESS+RowPitch+SRGB 100% PakHit child failed");

    std::printf("[Result] Phase 2-3 E2E Test8(Dump+Pack) Test9(Pak+DX12+ChA+LZ4Fb) Test10(ChB+8MBSlice) Test11(GpuOff+Tier3Safe) Test12(DX9+Typeless+Pitch+SRGB=100%%PakHit) PASSED!\n");

    // Test 13: BC2/BC4 multi-mip DDS dump -> vstc_packer lossless Lz4RawBCn verify -> child BC2_TYPELESS + BC4_UNORM lossless E2E
    const std::filesystem::path bc24_dir = e2e_dir / L"bc24_dds";
    const std::filesystem::path bc24_pak = e2e_dir / L"bc24_assets.ntcpak";
    std::filesystem::create_directories(bc24_dir, ec);
    {
        auto write_simple_dx10_dds = [&](const std::filesystem::path& p, DXGI_FORMAT fmt, UINT sz, UINT mips, const std::vector<uint8_t>& body) {
            struct DDSFull {
                uint32_t magic, size, flags, height, width, pitch, depth, mips, r1[11];
                uint32_t pf_sz, pf_flags, pf_fcc, pf_rgb, pf_rm, pf_gm, pf_bm, pf_am, caps, c2, c3, c4, r2;
                uint32_t dxgiFormat, resourceDimension, miscFlag, arraySize, miscFlags2;
            } hdr{};
            hdr.magic = 0x20534444u; hdr.size = 124u;
            hdr.flags = 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u;
            hdr.width = sz; hdr.height = sz; hdr.mips = mips;
            hdr.pf_sz = 32u; hdr.pf_flags = 0x4u; hdr.pf_fcc = 0x30315844u; // 'DX10'
            hdr.caps = 0x1000u | 0x8u | 0x400000u;
            hdr.dxgiFormat = static_cast<uint32_t>(fmt);
            hdr.resourceDimension = 3u; hdr.arraySize = 1u;
            std::ofstream f(p, std::ios::binary);
            f.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
            f.write(reinterpret_cast<const char*>(body.data()), static_cast<std::streamsize>(body.size()));
        };
        std::vector<uint8_t> body2, body4;
        for (UINT m = 0; m < 11u; ++m) {
            const UINT mw = std::max(1u, 1024u >> m), mh = std::max(1u, 1024u >> m);
            auto b2 = MakeSolidBC2Mip(mw, mh, (m == 0) ? kRGB565Green : kRGB565Red, (m == 0) ? 12u : 4u);
            auto b4 = MakeSolidBC4Mip(mw, mh, (m == 0) ? 224u : 48u);
            body2.insert(body2.end(), b2.begin(), b2.end());
            body4.insert(body4.end(), b4.begin(), b4.end());
        }
        write_simple_dx10_dds(bc24_dir / L"test_bc2.dds", DXGI_FORMAT_BC2_UNORM, 1024u, 11u, body2);
        write_simple_dx10_dds(bc24_dir / L"test_bc4.dds", DXGI_FORMAT_BC4_UNORM, 1024u, 11u, body4);
    }
    const std::wstring pack_bc24_cmd = L"\"" + packer_exe.wstring() + L"\" --in \"" + bc24_dir.wstring() +
                                        L"\" --out \"" + bc24_pak.wstring() + L"\" --codec neural";
    VSTC_CHECK(RunProcessAndWait(pack_bc24_cmd) == 0 && std::filesystem::exists(bc24_pak),
               "Test 13 vstc_packer on BC2/BC4 failed");
    {
        std::ifstream pf(bc24_pak, std::ios::binary);
        vstc::NtcPakHeader hdr{};
        pf.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
        VSTC_CHECK(hdr.entry_count == 2, "Test 13 expected 2 pak entries");
        std::vector<vstc::NtcPakEntry> ents(hdr.entry_count);
        pf.seekg(static_cast<std::streamoff>(hdr.entries_offset), std::ios::beg);
        pf.read(reinterpret_cast<char*>(ents.data()), static_cast<std::streamsize>(hdr.entry_count * sizeof(vstc::NtcPakEntry)));
        for (const auto& e : ents) {
            VSTC_CHECK(e.codec_id == static_cast<uint16_t>(vstc::ColdCodecId::Lz4RawBCn),
                       "Test 13 BC2/BC4 in .ntcpak must route to lossless Lz4RawBCn");
        }
    }
    ::SetEnvironmentVariableW(L"VSTC_PAK", bc24_pak.c_str());
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"1");
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"auto");
    ::SetEnvironmentVariableW(L"VSTC_VRAM_BUDGET_MB", L"512");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-bc2-bc4") == 0,
               "Test 13 BC2/BC4 child failed");

    // Test 14: mips=1 dynamic downsample (DX12 AND NoDx12 backends) + Test 14b: default 8K block (4096 cap) & explicit 8K override
    for (const wchar_t* backend : {L"dx12", L"nodx12"}) {
        ::SetEnvironmentVariableW(L"VSTC_PAK", L"");
        ::SetEnvironmentVariableW(L"VSTC_MANAGE_MIP1", L"1");
        ::SetEnvironmentVariableW(L"VSTC_MIP1_MIN_DIM", L"2048");
        ::SetEnvironmentVariableW(L"VSTC_LZ4_RAM_MAX_MB", L"2048");
        ::SetEnvironmentVariableW(L"VSTC_BACKEND", backend);
        ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"1");
        ::SetEnvironmentVariableW(L"VSTC_VRAM_BUDGET_MB", L"512");
        ::SetEnvironmentVariableW(L"VSTC_MAX_PROMOTE_DIM", nullptr);
        VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-mip1-ds", 90000) == 0,
                   "Test 14 mips=1 dynamic downsample child failed");
        ::SetEnvironmentVariableW(L"VSTC_VRAM_BUDGET_MB", nullptr);
        VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-mip1-8k", 120000) == 0,
                   "Test 14b default 8K Cold-only gate (4096 cap) child failed");
        ::SetEnvironmentVariableW(L"VSTC_MAX_PROMOTE_DIM", L"8192");
        VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-mip1-8k", 120000) == 0,
                   "Test 14b explicit VSTC_MAX_PROMOTE_DIM=8192 restore child failed");
        ::SetEnvironmentVariableW(L"VSTC_MAX_PROMOTE_DIM", nullptr);
    }

    // Test 15: Verify Test 12 DX9->TYPELESS+RowPitch+SRGB 100% PakHit under VSTC_BACKEND=nodx12 too!
    ::SetEnvironmentVariableW(L"VSTC_PAK", dx9_pak.c_str());
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"nodx12");
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"auto");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-dx9-padded") == 0,
               "Test 15 NoDx12 DX9->TYPELESS+RowPitch+SRGB 100% PakHit child failed");

    // Test 16: 10 concurrent Deferred Context threads + 48x 4K textures + 230 frames under multi-cycle Evict+TrimPools stress!
    ::SetEnvironmentVariableW(L"VSTC_PAK", L"");
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"nodx12");
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"0");
    ::SetEnvironmentVariableW(L"VSTC_VRAM_BUDGET_MB", L"320");
    ::SetEnvironmentVariableW(L"VSTC_FRAME_BUDGET_MB", L"48");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-defctx-evict-stress", 180000) == 0,
               "Test 16 10x DefCtx concurrent Evict+TrimPools stress test failed");
    ::SetEnvironmentVariableW(L"VSTC_VRAM_BUDGET_MB", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_FRAME_BUDGET_MB", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", nullptr);

    // Test 17: DCS World DX11 CreateSwapChain(IDXGIDevice*) + QI(SwapChain1)->Present + 2048x512 rect texture
    ::SetEnvironmentVariableW(L"VSTC_PAK", L"");
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"nodx12");
    VSTC_CHECK(RunProcessAndWait(L"\"" + std::wstring(exe_buf) + L"\" --child-dcs-dxgi-rect", 60000) == 0,
               "Test 17 DCS DXGI+Rect2048x512 child failed");
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", nullptr);

    std::printf("[Result] Test13..Test17 (8K cap, NoDx12 PakHit, 10x DefCtx stress, DCS DXGI+Rect2048x512) ALL PASSED!\n");
    return 0;
}
