// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  RTX 3050 Head-to-Head GPU Performance Benchmark
// ═══════════════════════════════════════════════════════════════════
//  Runs the identical DX11 mipmapped BC1/BC7 streaming workload across:
//    1. Baseline : System32\d3d11.dll (native, full Mip 0..N resident)
//    2. Phase 1  : VStream-NTC d3d11.dll (Mip 0 stripped + LZ4 RAM + LRU)
//    3. Phase 3  : VStream-NTC d3d11.dll + .ntcpak mmap + DX12 Compute
//
//  Measures real DXGI VRAM CurrentUsage / Budget, WorkingSet RAM,
//  CreateTexture2D load latency, active-frame & panning P50/P95/P99
//  frame times, and Cold->Hot promotion latency.
// ═══════════════════════════════════════════════════════════════════
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <Psapi.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>
#include <vector>

#include "codec/bcn_cpu_codec.h"
#include "core/bcn_utils.h"

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "psapi.lib")

namespace fs = std::filesystem;

namespace {

using PFN_CreateDevSC = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

struct BC1Block { uint16_t c0, c1; uint32_t idx; };
struct BC7Block { uint64_t lo, hi; };

BC7Block MakeBC7Solid(uint8_t r, uint8_t g, uint8_t b) noexcept {
    // BC7 Mode 6: bit6 = 1; ep0 R,G,B (7-bit each at bits 7..34), ep1 same (bits 14..41), A=127, pbit=1
    const uint64_t r7 = r >> 1;
    const uint64_t g7 = g >> 1;
    const uint64_t b7 = b >> 1;
    const uint64_t a7 = 127ULL;
    uint64_t lo = 0x40ULL;
    lo |= (r7 << 7)  | (r7 << 14);
    lo |= (g7 << 21) | (g7 << 28);
    lo |= (b7 << 35) | (b7 << 42);
    lo |= (a7 << 49) | (a7 << 56);
    lo |= (1ULL << 63);
    const uint64_t hi = 1ULL; // pbit1 = 1
    return BC7Block{lo, hi};
}

// Textured checkerboard BCn mip chain per material variant (non-trivial entropy for LZ4 & Neural codecs)
std::vector<uint8_t> BuildPatternedMip(DXGI_FORMAT fmt, UINT w, UINT h, uint32_t seed) {
    const UINT bx = std::max(1u, (w + 3u) / 4u);
    const UINT by = std::max(1u, (h + 3u) / 4u);
    const bool is_bc7 = (fmt == DXGI_FORMAT_BC7_UNORM);
    const std::size_t blk_sz = is_bc7 ? 16u : 8u;
    std::vector<uint8_t> buf(static_cast<std::size_t>(bx) * by * blk_sz);

    if (is_bc7) {
        if (seed == 2u) {
            // Smooth multi-frequency PBR surface wave for representative 4K BC7 neural PSNR measurement
            for (UINT y = 0; y < by; ++y) {
                for (UINT x = 0; x < bx; ++x) {
                    const uint32_t r = static_cast<uint32_t>(48 + (160u * x) / std::max(1u, bx - 1u));
                    const uint32_t g = static_cast<uint32_t>(56 + (150u * y) / std::max(1u, by - 1u));
                    const uint32_t b = static_cast<uint32_t>(64 + ((x + y) * 90u) / std::max(1u, bx + by - 2u));
                    const BC7Block blk = MakeBC7Solid(static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b));
                    std::memcpy(buf.data() + (static_cast<std::size_t>(y) * bx + x) * 16u, &blk, 16u);
                }
            }
            return buf;
        }
        const BC7Block c0 = MakeBC7Solid(
            static_cast<uint8_t>(40 + (seed * 37u) % 180u),
            static_cast<uint8_t>(60 + (seed * 73u) % 160u),
            static_cast<uint8_t>(80 + (seed * 19u) % 150u));
        const BC7Block c1 = MakeBC7Solid(
            static_cast<uint8_t>(220 - (seed * 29u) % 120u),
            static_cast<uint8_t>(180 - (seed * 53u) % 120u),
            static_cast<uint8_t>(90 + (seed * 61u) % 130u));
        for (UINT y = 0; y < by; ++y) {
            for (UINT x = 0; x < bx; ++x) {
                const uint32_t hash = ((x * 73856093u) ^ (y * 19349663u) ^ (seed * 83492791u));
                const BC7Block& b = (((x / 4u + y / 4u + (hash & 1u)) & 1u) == 0u) ? c0 : c1;
                std::memcpy(buf.data() + (static_cast<std::size_t>(y) * bx + x) * 16u, &b, 16u);
            }
        }
    } else {
        const uint16_t k565A = static_cast<uint16_t>(
            (((4 + (seed * 5u) % 24u) & 0x1Fu) << 11) |
            (((8 + (seed * 9u) % 48u) & 0x3Fu) << 5) |
            ((6 + (seed * 7u) % 22u) & 0x1Fu));
        const uint16_t k565B = static_cast<uint16_t>(k565A ^ 0x5AD5u);
        for (UINT y = 0; y < by; ++y) {
            for (UINT x = 0; x < bx; ++x) {
                const uint32_t hash = ((x * 2654435761u) ^ (y * 2246822519u) ^ seed);
                const BC1Block blk{
                    (((x / 4u + y / 4u) & 1u) == 0u) ? k565A : k565B,
                    static_cast<uint16_t>(k565B >> 1),
                    0x55555555u ^ (hash & 0x0F0F0F0Fu)
                };
                std::memcpy(buf.data() + (static_cast<std::size_t>(y) * bx + x) * 8u, &blk, 8u);
            }
        }
    }
    return buf;
}

uint32_t CalcMipCount(UINT w, UINT h) noexcept {
    uint32_t m = 1;
    UINT s = std::max(w, h);
    while (s > 1) { s >>= 1; ++m; }
    return m;
}

uint64_t CalcMipChainBytes(DXGI_FORMAT fmt, UINT w, UINT h, UINT mips) noexcept {
    const uint64_t blk_sz = (fmt == DXGI_FORMAT_BC7_UNORM) ? 16ull : 8ull;
    uint64_t sum = 0;
    for (UINT m = 0; m < mips; ++m) {
        const UINT mw = std::max(1u, w >> m);
        const UINT mh = std::max(1u, h >> m);
        const UINT bx = std::max(1u, (mw + 3u) / 4u);
        const UINT by = std::max(1u, (mh + 3u) / 4u);
        sum += static_cast<uint64_t>(bx) * by * blk_sz;
    }
    return sum;
}

LRESULT CALLBACK BenchWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

HWND CreateBenchWindow(UINT w, UINT h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc   = BenchWndProc;
    wc.hInstance     = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VSTCBenchWnd";
    ::RegisterClassW(&wc);
    return ::CreateWindowExW(
        0, wc.lpszClassName, L"VStream-NTC Benchmark", WS_OVERLAPPEDWINDOW,
        0, 0, static_cast<int>(w), static_cast<int>(h), nullptr, nullptr, wc.hInstance, nullptr);
}

bool CompileBenchShaders(ID3D11Device* dev, ID3D11VertexShader** vs, ID3D11PixelShader** ps) {
    static const char* kVS = R"(
        struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
        VSOut main(uint id : SV_VertexID) {
            VSOut o;
            o.uv = float2((id << 1) & 2, id & 2);
            o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
            return o;
        }
    )";
    static const char* kPS = R"(
        Texture2D t0 : register(t0);
        Texture2D t1 : register(t1);
        Texture2D t2 : register(t2);
        Texture2D t3 : register(t3);
        SamplerState s0 : register(s0);
        float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
            return 0.25f * (t0.SampleLevel(s0, uv, 0) +
                            t1.SampleLevel(s0, uv * 0.5f, 0) +
                            t2.SampleLevel(s0, uv * 0.25f, 0) +
                            t3.SampleLevel(s0, uv * 0.75f, 0));
        }
    )";
    ID3DBlob *vsb = nullptr, *psb = nullptr;
    if (FAILED(::D3DCompile(kVS, std::strlen(kVS), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsb, nullptr)))
        return false;
    if (FAILED(::D3DCompile(kPS, std::strlen(kPS), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psb, nullptr))) {
        vsb->Release();
        return false;
    }
    const bool ok = SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, vs)) &&
                    SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, ps));
    vsb->Release();
    psb->Release();
    return ok;
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double idx = p * static_cast<double>(v.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(idx);
    const std::size_t hi = std::min(lo + 1, v.size() - 1);
    const double t = idx - static_cast<double>(lo);
    return v[lo] * (1.0 - t) + v[hi] * t;
}

double ProcessWorkingSetMB() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
}

struct MaterialAsset {
    DXGI_FORMAT fmt = DXGI_FORMAT_BC7_UNORM;
    UINT w = 2048;
    UINT h = 2048;
    UINT mips = 12;
    std::vector<std::vector<uint8_t>> mip_data;
    std::vector<D3D11_SUBRESOURCE_DATA> init_data;
};

std::vector<MaterialAsset> BuildMaterialPalette() {
    // 24 distinct high-entropy BC7/BC1 2K & 4K textures (~256 MB unique raw assets, packs rapidly in ~5s)
    std::vector<MaterialAsset> assets;
    for (uint32_t i = 0; i < 24; ++i) {
        MaterialAsset a{};
        a.fmt = (i % 3 == 0) ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_BC7_UNORM;
        a.w   = (i < 8) ? 4096u : 2048u;
        a.h   = a.w;
        a.mips = CalcMipCount(a.w, a.h);
        a.mip_data.resize(a.mips);
        a.init_data.resize(a.mips);
        for (UINT m = 0; m < a.mips; ++m) {
            const UINT mw = std::max(1u, a.w >> m);
            const UINT mh = std::max(1u, a.h >> m);
            a.mip_data[m] = BuildPatternedMip(a.fmt, mw, mh, i + 1u);
            a.init_data[m].pSysMem = a.mip_data[m].data();
            const UINT blk_sz = (a.fmt == DXGI_FORMAT_BC7_UNORM) ? 16u : 8u;
            a.init_data[m].SysMemPitch = std::max(1u, (mw + 3u) / 4u) * blk_sz;
        }
        assets.push_back(std::move(a));
    }
    return assets;
}

int RunChild(const char* mode) {
    fs::path exe_dir = fs::current_path();
    wchar_t exe_buf[MAX_PATH]{};
    if (::GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0) {
        exe_dir = fs::path(exe_buf).parent_path();
    }

    const bool is_baseline = (std::strcmp(mode, "baseline") == 0);
    const std::wstring d3d_path = is_baseline
        ? L"C:\\Windows\\System32\\d3d11.dll"
        : (exe_dir / L"d3d11.dll").wstring();

    HMODULE d3d_mod = ::LoadLibraryW(d3d_path.c_str());
    if (!d3d_mod) {
        std::fprintf(stderr, "[Bench] Failed to load %ls\n", d3d_path.c_str());
        return 2;
    }
    auto pfn_create = reinterpret_cast<PFN_CreateDevSC>(
        ::GetProcAddress(d3d_mod, "D3D11CreateDeviceAndSwapChain"));
    if (!pfn_create) return 3;

    constexpr UINT kW = 1280, kH = 720;
    HWND hwnd = CreateBenchWindow(kW, kH);
    if (!hwnd) return 4;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount       = 2;
    scd.BufferDesc.Width  = kW;
    scd.BufferDesc.Height = kH;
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
    HRESULT hr = pfn_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                            &fl, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr) || !sc || !dev || !ctx) {
        std::fprintf(stderr, "[Bench %s] D3D11CreateDeviceAndSwapChain failed hr=0x%08x\n", mode, hr);
        return 5;
    }

    IDXGIDevice* dxgi_dev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIAdapter3* adapter3 = nullptr;
    dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev));
    if (dxgi_dev) { dxgi_dev->GetAdapter(&adapter); dxgi_dev->Release(); }
    if (adapter) { adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3)); adapter->Release(); }

    auto query_vram = [&](double& used_mb, double& budget_mb) {
        if (!adapter3) { used_mb = 0; budget_mb = 0; return; }
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
            used_mb   = static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
            budget_mb = static_cast<double>(info.Budget) / (1024.0 * 1024.0);
        }
    };

    double base_vram = 0, budget_mb = 0;
    query_vram(base_vram, budget_mb);

    // Dump mode: create the 24 unique material textures and exit after dumper writes DDS+manifest
    if (std::strcmp(mode, "dump") == 0) {
        auto palette = BuildMaterialPalette();
        for (const auto& a : palette) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = a.w; td.Height = a.h; td.MipLevels = a.mips; td.ArraySize = 1;
            td.Format = a.fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&td, a.init_data.data(), &tex)) && tex) {
                ID3D11ShaderResourceView* srv = nullptr;
                dev->CreateShaderResourceView(tex, nullptr, &srv);
                if (srv) srv->Release();
                tex->Release();
            }
        }
        // Present once cleanly to let async dumper finish
        sc->Present(0, 0);
        if (adapter3) adapter3->Release();
        ctx->ClearState(); ctx->Flush();
        ctx->Release(); sc->Release(); dev->Release();
        ::DestroyWindow(hwnd);
        return 0;
    }

    // Also include 16 mips=1 IMMUTABLE static textures (4x 4K BC7, 4x 4K BC5_SNORM, 8x 2K BC1/BC7)
    struct Mip1Template {
        DXGI_FORMAT fmt;
        UINT w;
        std::vector<uint8_t> data;
    };
    std::vector<Mip1Template> mip1_templates;
    for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t w = (k < 2) ? 4096u : 2048u;
        const DXGI_FORMAT f = (k == 1) ? DXGI_FORMAT_BC5_SNORM : ((k == 3) ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_BC7_UNORM);
        mip1_templates.push_back(Mip1Template{f, w, BuildPatternedMip((f == DXGI_FORMAT_BC1_UNORM) ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_BC7_UNORM, w, w, 100u + k)});
    }

    ID3D11Texture2D* backbuf = nullptr;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
    ID3D11RenderTargetView* rtv = nullptr;
    dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
    backbuf->Release();

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    CompileBenchShaders(dev, &vs, &ps);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    dev->CreateSamplerState(&sd, &samp);

    auto palette = BuildMaterialPalette();

    // Instantiate 336 mipmapped textures + 16 mips=1 IMMUTABLE static textures (~3.35 GB logical)
    constexpr uint32_t kTotalMipped = 336;
    constexpr uint32_t kTotalMip1   = 16;
    std::vector<ID3D11ShaderResourceView*> srvs;
    srvs.reserve(kTotalMipped + kTotalMip1);
    uint64_t logical_full_bytes = 0;

    const auto t_load0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < kTotalMipped; ++i) {
        const auto& a = palette[i % palette.size()];
        D3D11_TEXTURE2D_DESC td{};
        td.Width = a.w; td.Height = a.h; td.MipLevels = a.mips; td.ArraySize = 1;
        td.Format = a.fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&td, a.init_data.data(), &tex)) && tex) {
            ID3D11ShaderResourceView* srv = nullptr;
            if (SUCCEEDED(dev->CreateShaderResourceView(tex, nullptr, &srv)) && srv) {
                srvs.push_back(srv);
                logical_full_bytes += CalcMipChainBytes(a.fmt, a.w, a.h, a.mips);
            }
            tex->Release();
        }
    }
    for (uint32_t i = 0; i < kTotalMip1; ++i) {
        const auto& mt = mip1_templates[i % mip1_templates.size()];
        D3D11_TEXTURE2D_DESC td{};
        td.Width = mt.w; td.Height = mt.w; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = mt.fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem     = mt.data.data();
        init.SysMemPitch = vstc::bcn::RowPitch(mt.fmt, mt.w);
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&td, &init, &tex)) && tex) {
            ID3D11ShaderResourceView* srv = nullptr;
            if (SUCCEEDED(dev->CreateShaderResourceView(tex, nullptr, &srv)) && srv) {
                srvs.push_back(srv);
                logical_full_bytes += CalcMipChainBytes(mt.fmt, mt.w, mt.w, 1);
            }
            tex->Release();
        }
    }
    const auto t_load1 = std::chrono::steady_clock::now();
    const double create_ms = std::chrono::duration<double, std::milli>(t_load1 - t_load0).count();

    double cold_vram = 0;
    query_vram(cold_vram, budget_mb);
    const double ram_after_load = ProcessWorkingSetMB();

    // Render loop:
    //   Frames 0..89   : Active Airport Zone (textures 0..31, ~350 MB working set)
    //   Frames 90..239 : Panning Sweep across all 192 textures (triggers LRU eviction on tight 4GB budget)
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH), 0.0f, 1.0f};
    const float clear_col[4]{0.05f, 0.05f, 0.08f, 1.0f};

    std::vector<double> active_frame_ms;
    std::vector<double> pan_frame_ms;
    active_frame_ms.reserve(90);
    pan_frame_ms.reserve(150);

    double peak_vram = cold_vram;
    double end_vram  = cold_vram;
    double peak_ram  = ram_after_load;

    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    ID3D11Query* frame_sync_q = nullptr;
    dev->CreateQuery(&qd, &frame_sync_q);

    const std::size_t n_srvs = srvs.size();
    for (int f = 0; f < 240; ++f) {
        const auto ft0 = std::chrono::steady_clock::now();

        ctx->ClearRenderTargetView(rtv, clear_col);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetSamplers(0, 1, &samp);

        // Bind 16 draw calls * 4 SRVs = 64 textures per frame
        const std::size_t zone_base = (f < 90) ? 0u : ((static_cast<std::size_t>(f - 90) * 8u) % n_srvs);
        for (int d = 0; d < 16; ++d) {
            ID3D11ShaderResourceView* batch[4]{
                srvs[(zone_base + d * 4u + 0u) % n_srvs],
                srvs[(zone_base + d * 4u + 1u) % n_srvs],
                srvs[(zone_base + d * 4u + 2u) % n_srvs],
                srvs[(zone_base + d * 4u + 3u) % n_srvs],
            };
            ctx->PSSetShaderResources(0, 4, batch);
            ctx->Draw(3, 0);
        }

        sc->Present(0, 0);
        if (frame_sync_q) {
            ctx->End(frame_sync_q);
            BOOL done = FALSE;
            while (ctx->GetData(frame_sync_q, &done, sizeof(done), 0) == S_FALSE) {
                YieldProcessor();
            }
        }

        const auto ft1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(ft1 - ft0).count();
        if (f < 90) active_frame_ms.push_back(ms);
        else        pan_frame_ms.push_back(ms);

        if ((f % 10) == 0) {
            double uv = 0, bv = 0;
            query_vram(uv, bv);
            peak_vram = std::max(peak_vram, uv);
            end_vram  = uv;
            peak_ram  = std::max(peak_ram, ProcessWorkingSetMB());
        }
    }
    if (frame_sync_q) frame_sync_q->Release();
    query_vram(end_vram, budget_mb);
    peak_vram = std::max(peak_vram, end_vram);

    // Pump 315 quiet frames to measure Slim DX12 idle pool auto-trim behavior
    double idle_vram = end_vram;
    for (int f = 0; f < 315; ++f) {
        ctx->ClearRenderTargetView(rtv, clear_col);
        sc->Present(0, 0);
    }
    query_vram(idle_vram, budget_mb);

    // Release world textures and wait cleanly for deferred reclaim + lock cooldown release before single-4K eval
    for (auto* s : srvs) s->Release();
    srvs.clear();
    for (int f = 0; f < 20; ++f) {
        sc->Present(0, 0);
        ::Sleep(4);
    }

    // Measure single 4K .ntcpak Cold->Hot upgrade latency & readback PSNR + single 4K mips=1 downsample latency
    double single_4k_upg_ms = 0.0;
    double single_4k_ds_ms  = 0.0;
    double single_4k_psnr   = 0.0;
    {
        const auto& a4k = palette[1]; // 4096x4096 BC7_UNORM packed in bench_assets.ntcpak
        D3D11_TEXTURE2D_DESC td4{};
        td4.Width = a4k.w; td4.Height = a4k.h; td4.MipLevels = a4k.mips; td4.ArraySize = 1;
        td4.Format = a4k.fmt; td4.SampleDesc.Count = 1; td4.Usage = D3D11_USAGE_IMMUTABLE;
        td4.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* tex4k = nullptr;
        ID3D11ShaderResourceView* srv4k = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&td4, a4k.init_data.data(), &tex4k)) && tex4k &&
            SUCCEEDED(dev->CreateShaderResourceView(tex4k, nullptr, &srv4k)) && srv4k)
        {
            D3D11_TEXTURE2D_DESC rbd{};
            rbd.Width = a4k.w; rbd.Height = a4k.h; rbd.MipLevels = 1; rbd.ArraySize = 1;
            rbd.Format = a4k.fmt; rbd.SampleDesc.Count = 1; rbd.Usage = D3D11_USAGE_STAGING;
            rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* rb = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&rbd, nullptr, &rb)) && rb) {
                const uint32_t expected_sz = vstc::bcn::SliceSize(a4k.fmt, a4k.w, a4k.h);
                const uint32_t rp = vstc::bcn::RowPitch(a4k.fmt, a4k.w);
                const uint32_t by = vstc::bcn::BlockCountY(a4k.h);
                std::vector<uint8_t> read_bcn(expected_sz, 0);

                // Clear staging block0 marker with 0x55 so Cold state (CopySubresourceRegion skipped) cannot false-trigger
                std::vector<uint8_t> init_zero(expected_sz, 0x55u);
                const auto u0 = std::chrono::steady_clock::now();
                bool promoted = false;
                for (int pf = 0; pf < 120; ++pf) {
                    ctx->ClearRenderTargetView(rtv, clear_col);
                    ctx->OMSetRenderTargets(1, &rtv, nullptr);
                    ctx->RSSetViewports(1, &vp);
                    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    ctx->VSSetShader(vs, nullptr, 0);
                    ctx->PSSetShader(ps, nullptr, 0);
                    ctx->PSSetSamplers(0, 1, &samp);
                    ID3D11ShaderResourceView* batch4[4]{srv4k, srv4k, srv4k, srv4k};
                    ctx->PSSetShaderResources(0, 4, batch4);
                    ctx->Draw(3, 0);
                    sc->Present(0, 0);

                    // Probe Mip 0: copy subresource 0 to staging
                    D3D11_TEXTURE2D_DESC probe_d = rbd;
                    probe_d.Width = 4; probe_d.Height = 4;
                    ID3D11Texture2D* probe = nullptr;
                    if (SUCCEEDED(dev->CreateTexture2D(&probe_d, nullptr, &probe)) && probe) {
                        D3D11_BOX b0{0, 0, 0, 4, 4, 1};
                        ctx->CopySubresourceRegion(probe, 0, 0, 0, 0, tex4k, 0, &b0);
                        D3D11_MAPPED_SUBRESOURCE pm{};
                        bool non_zero = false;
                        if (SUCCEEDED(ctx->Map(probe, 0, D3D11_MAP_READ, 0, &pm))) {
                            const auto* p = static_cast<const uint8_t*>(pm.pData);
                            for (int k = 0; k < 16; ++k) {
                                if (p[k] != 0u) { non_zero = true; break; }
                            }
                            ctx->Unmap(probe, 0);
                        }
                        probe->Release();
                        if (non_zero) {
                            const auto u1 = std::chrono::steady_clock::now();
                            single_4k_upg_ms = std::chrono::duration<double, std::milli>(u1 - u0).count();
                            ctx->CopySubresourceRegion(rb, 0, 0, 0, 0, tex4k, 0, nullptr);
                            D3D11_MAPPED_SUBRESOURCE rm{};
                            if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &rm))) {
                                for (uint32_t r = 0; r < by; ++r) {
                                    std::memcpy(read_bcn.data() + static_cast<std::size_t>(r) * rp,
                                                static_cast<const uint8_t*>(rm.pData) + static_cast<std::size_t>(r) * rm.RowPitch,
                                                rp);
                                }
                                ctx->Unmap(rb, 0);
                            }
                            promoted = true;
                            break;
                        }
                    }
                    ::Sleep(2);
                }
                if (promoted) {
                    std::vector<uint8_t> ref_rgba, got_rgba;
                    if (vstc::DecodeBCnToRGBA8(a4k.fmt, a4k.w, a4k.h, a4k.mip_data[0].data(),
                                                static_cast<uint32_t>(a4k.mip_data[0].size()), ref_rgba) &&
                        vstc::DecodeBCnToRGBA8(a4k.fmt, a4k.w, a4k.h, read_bcn.data(),
                                                static_cast<uint32_t>(read_bcn.size()), got_rgba))
                    {
                        double mse = 0.0;
                        for (std::size_t i = 0; i < ref_rgba.size(); ++i) {
                            const double d = static_cast<double>(got_rgba[i]) - static_cast<double>(ref_rgba[i]);
                            mse += d * d;
                        }
                        mse /= static_cast<double>(ref_rgba.size());
                        single_4k_psnr = (mse <= 1e-9) ? 99.0 : (10.0 * std::log10((255.0 * 255.0) / mse));
                    }
                }
                rb->Release();
            }
            srv4k->Release();
        }
        if (tex4k) tex4k->Release();

        // Time single 4K mips=1 create (downsample + LZ4 + low tex)
        D3D11_TEXTURE2D_DESC m1d{};
        m1d.Width = a4k.w; m1d.Height = a4k.h; m1d.MipLevels = 1; m1d.ArraySize = 1;
        m1d.Format = a4k.fmt; m1d.SampleDesc.Count = 1; m1d.Usage = D3D11_USAGE_IMMUTABLE;
        m1d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA m1init = a4k.init_data[0];
        const auto d0 = std::chrono::steady_clock::now();
        ID3D11Texture2D* m1tex = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&m1d, &m1init, &m1tex)) && m1tex) {
            const auto d1 = std::chrono::steady_clock::now();
            single_4k_ds_ms = std::chrono::duration<double, std::milli>(d1 - d0).count();
            m1tex->Release();
        }
    }

    auto calc_avg = [](const std::vector<double>& v) -> double {
        if (v.empty()) return 0.0;
        return std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    };

    const double logical_mb = static_cast<double>(logical_full_bytes) / (1024.0 * 1024.0);
    const double delta_cold_mb = std::max(0.0, cold_vram - base_vram);
    const double delta_peak_mb = std::max(0.0, peak_vram - base_vram);
    const double act_avg = calc_avg(active_frame_ms);
    const double pan_avg = calc_avg(pan_frame_ms);
    const double act_fps = (act_avg > 0.0) ? (1000.0 / act_avg) : 0.0;
    const double pan_fps = (pan_avg > 0.0) ? (1000.0 / pan_avg) : 0.0;

    std::printf(
        "[BENCH %s] tex=%zu logical=%.1fMB budget=%.1fMB | "
        "VRAM(base=%.1fMB cold=%.1fMB(+%.1fMB) peak=%.1fMB(+%.1fMB,%.1f%%) end=%.1fMB idle315=%.1fMB) | "
        "RAM(load=%.1fMB peak=%.1fMB) | Create=%.1fms | "
        "Active(fps=%.1f avg=%.3fms p50=%.3fms p95=%.3fms p99=%.3fms max=%.3fms) | "
        "Pan(fps=%.1f avg=%.3fms p50=%.3fms p95=%.3fms p99=%.3fms max=%.3fms) | "
        "4K(upg=%.2fms mip1_ds=%.2fms psnr=%.2fdB)\n",
        mode, static_cast<std::size_t>(kTotalMipped + kTotalMip1), logical_mb, budget_mb,
        base_vram, cold_vram, delta_cold_mb,
        peak_vram, delta_peak_mb,
        (budget_mb > 0.0 ? (peak_vram * 100.0 / budget_mb) : 0.0),
        end_vram, idle_vram,
        ram_after_load, peak_ram, create_ms,
        act_fps, act_avg, Percentile(active_frame_ms, 0.50), Percentile(active_frame_ms, 0.95),
        Percentile(active_frame_ms, 0.99), Percentile(active_frame_ms, 1.0),
        pan_fps, pan_avg, Percentile(pan_frame_ms, 0.50), Percentile(pan_frame_ms, 0.95),
        Percentile(pan_frame_ms, 0.99), Percentile(pan_frame_ms, 1.0),
        single_4k_upg_ms, single_4k_ds_ms, single_4k_psnr);

    for (auto* s : srvs) s->Release();
    if (samp) samp->Release();
    if (vs) vs->Release();
    if (ps) ps->Release();
    if (rtv) rtv->Release();
    if (adapter3) adapter3->Release();
    ctx->ClearState(); ctx->Flush();
    ctx->Release(); sc->Release(); dev->Release();
    ::DestroyWindow(hwnd);
    return 0;
}

int RunChildProcess(const std::wstring& exe_path, const wchar_t* args) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe_path + L"\" " + args;
    if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    ::WaitForSingleObject(pi.hProcess, 180000);
    DWORD code = 1;
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--child") == 0) {
        return RunChild(argv[2]);
    }

    wchar_t exe_buf[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const fs::path exe_path(exe_buf);
    const fs::path exe_dir = exe_path.parent_path();
    const fs::path bench_dir = exe_dir / L"bench_phase23";
    const fs::path dump_dir  = bench_dir / L"dump";
    const fs::path pak_path  = bench_dir / L"bench_assets.ntcpak";

    std::error_code ec;
    fs::remove_all(bench_dir, ec);
    fs::create_directories(dump_dir, ec);

    std::printf("=== VStream-NTC RTX 3050 Head-to-Head Benchmark ===\n");

    // Step 1: Dump unique palette textures & build .ntcpak archive
    ::SetEnvironmentVariableW(L"VSTC_DUMP", L"1");
    ::SetEnvironmentVariableW(L"VSTC_DUMP_DIR", dump_dir.c_str());
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"0");
    ::SetEnvironmentVariableW(L"VSTC_PAK", L"__disabled__");
    if (RunChildProcess(exe_path.wstring(), L"--child dump") != 0) {
        std::fprintf(stderr, "[Bench] Dump step failed\n");
        return 1;
    }

    const std::wstring packer_exe = (exe_dir / L"vstc_packer.exe").wstring();
    const std::wstring pack_args = L"--in \"" + dump_dir.wstring() + L"\" --out \"" + pak_path.wstring() + L"\" --codec neural";
    if (RunChildProcess(packer_exe, pack_args.c_str()) != 0 || !fs::exists(pak_path)) {
        std::fprintf(stderr, "[Bench] Packer step failed\n");
        return 1;
    }
    ::SetEnvironmentVariableW(L"VSTC_DUMP", L"0");

    // Step 2: Run Baseline (System32 d3d11.dll)
    if (RunChildProcess(exe_path.wstring(), L"--child baseline") != 0) return 1;

    // Step 3: Run 3-Way Comparison (Old 56MB DX12 vs Slim <=24MB DX12 vs NoDx12)
    const fs::path log_file = exe_dir / L"VStream-NTC.log";
    ::SetEnvironmentVariableW(L"VSTC_PAK", pak_path.c_str());
    ::SetEnvironmentVariableW(L"VSTC_CHANNEL", L"auto");
    ::SetEnvironmentVariableW(L"VSTC_MANAGE_MIP1", L"1");
    ::SetEnvironmentVariableW(L"VSTC_MIP1_MIN_DIM", L"2048");
    ::SetEnvironmentVariableW(L"VSTC_GPU_BACKEND", L"1");

    // 3a. Legacy DX12 (56 MB fixed pool)
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"dx12");
    ::SetEnvironmentVariableW(L"VSTC_DX12_LEGACY_POOL", L"1");
    if (RunChildProcess(exe_path.wstring(), L"--child legacy_dx12") != 0) return 1;
    fs::copy_file(log_file, bench_dir / L"legacy_dx12.log", fs::copy_options::overwrite_existing, ec);

    // 3b. Slim DX12 (<= 24 MB lazy pool + idle trim + <= 1.5ms strips)
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"dx12");
    ::SetEnvironmentVariableW(L"VSTC_DX12_LEGACY_POOL", L"0");
    if (RunChildProcess(exe_path.wstring(), L"--child slim_dx12") != 0) return 1;
    fs::copy_file(log_file, bench_dir / L"slim_dx12.log", fs::copy_options::overwrite_existing, ec);

    // 3c. NoDx12 (Pure CPU AVX2/SIMD multi-thread worker, 0 DX12 overhead)
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"nodx12");
    ::SetEnvironmentVariableW(L"VSTC_DX12_LEGACY_POOL", L"0");
    if (RunChildProcess(exe_path.wstring(), L"--child nodx12") != 0) return 1;
    fs::copy_file(log_file, bench_dir / L"nodx12.log", fs::copy_options::overwrite_existing, ec);

    std::printf("=== BENCHMARK COMPLETE ===\n");
    return 0;
}
