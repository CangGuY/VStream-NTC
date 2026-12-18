#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Proxy DLL entry & DXGI SwapChain hook interface
// ═══════════════════════════════════════════════════════════════════
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <cstddef>
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

namespace vstc::entry {

inline constexpr std::size_t kTrampolineCount = 49;

// Resolve real System32\d3d11.dll exports into g_real_d3d11_procs
// and real function pointers for D3D11CreateDevice / CreateDeviceAndSwapChain.
bool LoadRealD3D11();
void UnloadRealD3D11();

// Install MinHook hooks on IDXGIFactory::CreateSwapChain and
// IDXGIFactory2::CreateSwapChainForHwnd so apps that call
// D3D11CreateDevice + CreateSwapChainForHwnd also trigger OnPrePresent.
bool InstallDXGIHooks(ID3D11Device* real_device);
void EnsureSwapChainPresentHooked(IDXGISwapChain* real_sc);
void EnsureSwapChainPresent1Hooked(IDXGISwapChain1* real_sc1);
void RegisterPrimarySwapChain(IDXGISwapChain* real_sc);
bool EnterPresentHookScope() noexcept;
void ExitPresentHookScope() noexcept;
void RemoveDXGIHooks();
void RearmCrashObserverVEH() noexcept;

} // namespace vstc::entry

extern "C" {

// Referenced by trampoline_x64.asm (49 passthrough exports)
extern FARPROC g_real_d3d11_procs[vstc::entry::kTrampolineCount];

// Intercepted exports mapped in exports.def
HRESULT WINAPI VSTC_D3D11CreateDevice(
    IDXGIAdapter*            pAdapter,
    D3D_DRIVER_TYPE          DriverType,
    HMODULE                  Software,
    UINT                     Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT                     FeatureLevels,
    UINT                     SDKVersion,
    ID3D11Device**           ppDevice,
    D3D_FEATURE_LEVEL*       pFeatureLevel,
    ID3D11DeviceContext**    ppImmediateContext);

HRESULT WINAPI VSTC_D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter*               pAdapter,
    D3D_DRIVER_TYPE             DriverType,
    HMODULE                     Software,
    UINT                        Flags,
    const D3D_FEATURE_LEVEL*    pFeatureLevels,
    UINT                        FeatureLevels,
    UINT                        SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain**            ppSwapChain,
    ID3D11Device**              ppDevice,
    D3D_FEATURE_LEVEL*          pFeatureLevel,
    ID3D11DeviceContext**       ppImmediateContext);

} // extern "C"
