// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  d3d11.dll Proxy Entry, Trampoline Table & DXGI Hooks
// ═══════════════════════════════════════════════════════════════════
#include "entry/d3d11_proxy_entry.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <string>

#pragma warning(push)
#pragma warning(disable : 4091)
#include <DbgHelp.h>
#pragma warning(pop)

#include <MinHook.h>

#include "core/vstc_core.h"
#include "core/vstc_log.h"
#include "entry/process_filter.h"
#include "proxy/context_proxy.h"
#include "proxy/device_proxy.h"
#include "proxy/swapchain_proxy.h"

extern "C" FARPROC g_real_d3d11_procs[vstc::entry::kTrampolineCount]{};

namespace {

using PFN_D3D11CreateDevice = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

using PFN_D3D11CreateDeviceAndSwapChain = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);

using PFN_CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

using PFN_Present  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

// Must match trampoline_x64.asm indices 0..48 identically.
constexpr const char* kTrampolineNames[vstc::entry::kTrampolineCount] = {
    "D3D11CreateDeviceForD3D12",
    "D3DKMTCloseAdapter",
    "D3DKMTDestroyAllocation",
    "D3DKMTDestroyContext",
    "D3DKMTDestroyDevice",
    "D3DKMTDestroySynchronizationObject",
    "D3DKMTPresent",
    "D3DKMTQueryAdapterInfo",
    "D3DKMTSetDisplayPrivateDriverFormat",
    "D3DKMTSignalSynchronizationObject",
    "D3DKMTUnlock",
    "D3DKMTWaitForSynchronizationObject",
    "EnableFeatureLevelUpgrade",
    "OpenAdapter10",
    "OpenAdapter10_2",
    "CreateDirect3D11DeviceFromDXGIDevice",
    "CreateDirect3D11SurfaceFromDXGISurface",
    "D3D11CoreCreateDevice",
    "D3D11CoreCreateLayeredDevice",
    "D3D11CoreGetLayeredDeviceSize",
    "D3D11CoreRegisterLayers",
    "D3D11On12CreateDevice",
    "D3DKMTCreateAllocation",
    "D3DKMTCreateContext",
    "D3DKMTCreateDevice",
    "D3DKMTCreateSynchronizationObject",
    "D3DKMTEscape",
    "D3DKMTGetContextSchedulingPriority",
    "D3DKMTGetDeviceState",
    "D3DKMTGetDisplayModeList",
    "D3DKMTGetMultisampleMethodList",
    "D3DKMTGetRuntimeData",
    "D3DKMTGetSharedPrimaryHandle",
    "D3DKMTLock",
    "D3DKMTOpenAdapterFromHdc",
    "D3DKMTOpenResource",
    "D3DKMTQueryAllocationResidency",
    "D3DKMTQueryResourceInfo",
    "D3DKMTRender",
    "D3DKMTSetAllocationPriority",
    "D3DKMTSetContextSchedulingPriority",
    "D3DKMTSetDisplayMode",
    "D3DKMTSetGammaRamp",
    "D3DKMTSetVidPnSourceOwner",
    "D3DKMTWaitForVerticalBlankEvent",
    "D3DPerformance_BeginEvent",
    "D3DPerformance_EndEvent",
    "D3DPerformance_GetStatus",
    "D3DPerformance_SetMarker",
};

HMODULE                           g_real_d3d11                  = nullptr;
PFN_D3D11CreateDevice             g_real_create_device          = nullptr;
PFN_D3D11CreateDeviceAndSwapChain g_real_create_dev_swapchain   = nullptr;
std::once_flag                    g_load_once;
std::atomic<bool>                 g_passthrough_only{false};

std::mutex                        g_hook_mutex;
bool                              g_mh_inited                   = false;
bool                              g_factory_hooked              = false;
bool                              g_present_hooked              = false;
bool                              g_present1_hooked             = false;
std::atomic<IDXGISwapChain*>      g_primary_swapchain{nullptr};

PFN_CreateSwapChain               g_orig_create_swapchain       = nullptr;
PFN_CreateSwapChainForHwnd        g_orig_create_sc_for_hwnd     = nullptr;
PFN_Present                       g_orig_present                = nullptr;
PFN_Present1                      g_orig_present1               = nullptr;

thread_local bool                 g_in_present_hook             = false;

void* GetVTableSlot(void* obj, std::size_t slot) noexcept {
    auto** vtable = *reinterpret_cast<void***>(obj);
    return vtable[slot];
}

std::wstring GetModulePathFromAddress(void* addr) {
    if (!addr) return {};
    HMODULE mod = nullptr;
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr), &mod) || !mod)
    {
        return {};
    }
    wchar_t path[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(mod, path, MAX_PATH);
    return (len > 0 && len < MAX_PATH) ? std::wstring(path, len) : std::wstring{};
}

bool IsSameComObject(IUnknown* a, IUnknown* b) noexcept {
    if (!a || !b) return false;
    if (a == b) return true;
    IUnknown* ua = nullptr;
    IUnknown* ub = nullptr;
    const bool ok_a = SUCCEEDED(a->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&ua))) && ua;
    const bool ok_b = SUCCEEDED(b->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&ub))) && ub;
    const bool same = ok_a && ok_b && (ua == ub);
    if (ua) ua->Release();
    if (ub) ub->Release();
    return same;
}

IUnknown* UnwrapDeviceIfProxy(IUnknown* dev) noexcept {
    if (!dev || !vstc::g_core) return dev;
    if (auto* dp = vstc::g_core->GetDeviceProxy()) {
        if (dev == static_cast<IUnknown*>(static_cast<ID3D11Device*>(dp)))
            return dp->Real();
    }
    return dev;
}

bool IsPrimarySwapChain(IDXGISwapChain* sc) noexcept {
    if (!sc || !vstc::g_core || !vstc::g_core->IsInitialised())
        return false;
    if (sc == g_primary_swapchain.load(std::memory_order_acquire))
        return true;

    ID3D11Device* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
        const bool match = IsSameComObject(dev, vstc::g_core->RealDevice());
        dev->Release();
        if (match) {
            g_primary_swapchain.store(sc, std::memory_order_release);
            return true;
        }
    }
    return false;
}

HRESULT STDMETHODCALLTYPE Hooked_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_in_present_hook && IsPrimarySwapChain(sc)) {
        g_in_present_hook = true;
        vstc::g_core->OnPrePresent();
        const HRESULT hr = g_orig_present(sc, sync, flags);
        g_in_present_hook = false;
        return hr;
    }
    return g_orig_present(sc, sync, flags);
}

HRESULT STDMETHODCALLTYPE Hooked_Present1(
    IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
{
    if (!g_in_present_hook && IsPrimarySwapChain(sc)) {
        g_in_present_hook = true;
        vstc::g_core->OnPrePresent();
        const HRESULT hr = g_orig_present1(sc, sync, flags, params);
        g_in_present_hook = false;
        return hr;
    }
    return g_orig_present1(sc, sync, flags, params);
}

HRESULT STDMETHODCALLTYPE Hooked_CreateSwapChain(
    IDXGIFactory*         factory,
    IUnknown*             pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain**      ppSwapChain)
{
    IUnknown* real_dev = UnwrapDeviceIfProxy(pDevice);
    const bool is_primary = vstc::g_core && vstc::g_core->IsInitialised() &&
                            IsSameComObject(real_dev, vstc::g_core->RealDevice());
    const HRESULT hr = g_orig_create_swapchain(factory, real_dev, pDesc, ppSwapChain);
    if (is_primary && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        IDXGISwapChain* real_sc = *ppSwapChain;
        vstc::entry::EnsureSwapChainPresentHooked(real_sc);
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(real_sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
            vstc::entry::EnsureSwapChainPresent1Hooked(sc1);
            sc1->Release();
        }
        *ppSwapChain = new vstc::SwapChainProxy(real_sc, vstc::g_core);
        real_sc->Release();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_CreateSwapChainForHwnd(
    IDXGIFactory2*                         factory,
    IUnknown*                              pDevice,
    HWND                                   hWnd,
    const DXGI_SWAP_CHAIN_DESC1*           pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput*                           pRestrictToOutput,
    IDXGISwapChain1**                      ppSwapChain)
{
    IUnknown* real_dev = UnwrapDeviceIfProxy(pDevice);
    const bool is_primary = vstc::g_core && vstc::g_core->IsInitialised() &&
                            IsSameComObject(real_dev, vstc::g_core->RealDevice());
    const HRESULT hr = g_orig_create_sc_for_hwnd(
        factory, real_dev, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
    if (is_primary && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        g_primary_swapchain.store(*ppSwapChain, std::memory_order_release);
        vstc::entry::EnsureSwapChainPresentHooked(*ppSwapChain);
        vstc::entry::EnsureSwapChainPresent1Hooked(*ppSwapChain);
    }
    return hr;
}

LPTOP_LEVEL_EXCEPTION_FILTER g_prev_uef = nullptr;
PVOID                        g_veh_handle = nullptr;
std::atomic_flag             g_crash_captured = ATOMIC_FLAG_INIT;
std::atomic<uint32_t>        g_veh_log_count{0};
std::mutex                   g_veh_rearm_mutex;

using PFN_MiniDumpWriteDump = BOOL(WINAPI*)(
    HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
    PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

constexpr bool IsFatalHardwareException(DWORD code) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        case EXCEPTION_STACK_OVERFLOW:
        case EXCEPTION_DATATYPE_MISALIGNMENT:
            return true;
        default:
            return false;
    }
}

void RecordFatalCrash(EXCEPTION_POINTERS* ep, const char* source, bool write_minidump) noexcept {
    if (!ep || !ep->ExceptionRecord) return;

    const auto* rec = ep->ExceptionRecord;
    HMODULE mod = nullptr;
    wchar_t mod_name[MAX_PATH]{L"?"};
    ::GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(rec->ExceptionAddress), &mod);

    if (!write_minidump) {
        // Filter Win32 IsBadReadPtr / IsBadStringPtr SEH probes inside kernel modules
        if (mod != nullptr &&
            (mod == ::GetModuleHandleW(L"KERNELBASE.dll") || mod == ::GetModuleHandleW(L"kernel32.dll")))
        {
            return;
        }
        if (g_veh_log_count.fetch_add(1, std::memory_order_acq_rel) >= 8u) {
            return;
        }
    } else {
        if (g_crash_captured.test_and_set(std::memory_order_acq_rel)) return;
    }

    if (mod) {
        ::GetModuleFileNameW(mod, mod_name, MAX_PATH);
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(mod);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(rec->ExceptionAddress);
    const unsigned long long offset = mod ? static_cast<unsigned long long>(addr - base) : 0ull;

    uint64_t stage_frame = 0;
    const char* stage = vstc::log::GetLastStage(&stage_frame);

    char av_detail[128]{};
    if ((rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         rec->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        rec->NumberParameters >= 2)
    {
        const char* op = (rec->ExceptionInformation[0] == 1) ? "WRITE"
                       : (rec->ExceptionInformation[0] == 8) ? "DEP"
                       : "READ";
        std::snprintf(av_detail, sizeof(av_detail), " | access=%s target=0x%llX",
                      op, static_cast<unsigned long long>(rec->ExceptionInformation[1]));
    }

    char msg[1024]{};
    std::snprintf(
        msg, sizeof(msg),
        "[VSTC CRASH] [%s] [tid=%5lu] code=0x%08lX addr=%p mod=%ls+0x%llX stage=%s(frame=%llu)%s\n",
        source ? source : "?",
        ::GetCurrentThreadId(),
        rec->ExceptionCode,
        rec->ExceptionAddress,
        mod_name,
        offset,
        stage ? stage : "?",
        static_cast<unsigned long long>(stage_frame),
        av_detail);
    vstc::log::WriteCrashLogDirect(msg);

    if (!write_minidump) return;

    // Best-effort minidump using late-bound dbghelp.dll beside d3d11.dll (UEF only)
    wchar_t dmp_path[MAX_PATH]{};
    vstc::log::BuildSiblingPathW(L"VStream-NTC-crash.dmp", dmp_path, MAX_PATH);
    HMODULE dbghelp = ::LoadLibraryW(L"dbghelp.dll");
    if (dbghelp) {
        auto write_dump = reinterpret_cast<PFN_MiniDumpWriteDump>(
            ::GetProcAddress(dbghelp, "MiniDumpWriteDump"));
        if (write_dump) {
            HANDLE df = ::CreateFileW(
                dmp_path,
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (df != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{};
                mei.ThreadId          = ::GetCurrentThreadId();
                mei.ExceptionPointers = ep;
                mei.ClientPointers    = FALSE;
                const BOOL ok = write_dump(
                    ::GetCurrentProcess(),
                    ::GetCurrentProcessId(),
                    df,
                    MiniDumpNormal,
                    &mei,
                    nullptr,
                    nullptr);
                ::CloseHandle(df);

                char dmp_msg[512]{};
                std::snprintf(dmp_msg, sizeof(dmp_msg),
                              "[VSTC CRASH] Minidump %s (%ls)\n",
                              ok ? "written" : "failed",
                              dmp_path);
                vstc::log::WriteCrashLogDirect(dmp_msg);
            }
        }
        ::FreeLibrary(dbghelp);
    }
}

LONG CALLBACK VSTC_VectoredCrashHandler(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord && IsFatalHardwareException(ep->ExceptionRecord->ExceptionCode)) {
        RecordFatalCrash(ep, "VEH", false);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI VSTC_UnhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
    RecordFatalCrash(ep, "UEF", true);
    return g_prev_uef ? g_prev_uef(ep) : EXCEPTION_CONTINUE_SEARCH;
}

std::mutex g_core_init_mutex;

bool InitCoreAndProxies(
    D3D_DRIVER_TYPE      driver_type,
    UINT                 create_flags,
    bool                 allow_primary,
    const std::wstring&  caller_base,
    ID3D11Device*        real_dev,
    ID3D11DeviceContext* real_ctx,
    ID3D11Device**       ppDevice,
    ID3D11DeviceContext** ppImmediateContext)
{
    const bool is_hw_driver =
        (driver_type != D3D_DRIVER_TYPE_WARP &&
         driver_type != D3D_DRIVER_TYPE_REFERENCE &&
         driver_type != D3D_DRIVER_TYPE_NULL);

    bool wrap_primary = false;
    {
        std::lock_guard lock(g_core_init_mutex);
        if (allow_primary && is_hw_driver && (!vstc::g_core || !vstc::g_core->IsInitialised())) {
            if (!vstc::g_core) {
                vstc::g_core = new vstc::VSTCCore();
            }
            if (vstc::g_core->Init(real_dev, real_ctx)) {
                wrap_primary = true;
            }
        }
    }

    if (!wrap_primary) {
        VSTC_LOG("Entry", "Auxiliary D3D11 device passed through raw (driver=%d, flags=0x%X, caller=%ls)",
                 static_cast<int>(driver_type), create_flags,
                 caller_base.empty() ? L"?" : caller_base.c_str());
        if (ppDevice) {
            *ppDevice = real_dev;
        } else if (real_dev) {
            real_dev->Release();
        }
        if (ppImmediateContext) {
            *ppImmediateContext = real_ctx;
        } else if (real_ctx) {
            real_ctx->Release();
        }
        return false;
    }

    vstc::entry::InstallDXGIHooks(real_dev);

    auto* dev_proxy = new vstc::DeviceProxy(real_dev, vstc::g_core);
    if (ppDevice) {
        *ppDevice = dev_proxy;
        real_dev->Release();
    } else {
        dev_proxy->Release();
    }

    if (ppImmediateContext) {
        *ppImmediateContext = new vstc::ContextProxy(real_ctx, vstc::g_core);
    }
    if (real_ctx) {
        real_ctx->Release();
    }
    return true;
}

} // namespace

namespace vstc::entry {

bool LoadRealD3D11() {
    std::call_once(g_load_once, []() {
        wchar_t sys_dir[MAX_PATH]{};
        const UINT len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
        if (len == 0 || len >= MAX_PATH - 12) return;

        wcscat_s(sys_dir, L"\\d3d11.dll");
        g_real_d3d11 = ::LoadLibraryW(sys_dir);
        if (!g_real_d3d11) return;

        g_real_create_device = reinterpret_cast<PFN_D3D11CreateDevice>(
            ::GetProcAddress(g_real_d3d11, "D3D11CreateDevice"));
        g_real_create_dev_swapchain = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
            ::GetProcAddress(g_real_d3d11, "D3D11CreateDeviceAndSwapChain"));

        for (std::size_t i = 0; i < kTrampolineCount; ++i) {
            g_real_d3d11_procs[i] = ::GetProcAddress(g_real_d3d11, kTrampolineNames[i]);
        }
    });
    return g_real_d3d11 != nullptr && g_real_create_device != nullptr;
}

void UnloadRealD3D11() {
    RemoveDXGIHooks();
    if (vstc::g_core) {
        delete vstc::g_core;
        vstc::g_core = nullptr;
    }
    if (g_real_d3d11) {
        ::FreeLibrary(g_real_d3d11);
        g_real_d3d11 = nullptr;
    }
}

bool InstallDXGIHooks(ID3D11Device* real_device) {
    if (!real_device) return false;
    std::lock_guard lock(g_hook_mutex);
    if (g_factory_hooked) return true;

    if (!g_mh_inited) {
        if (MH_Initialize() != MH_OK) return false;
        g_mh_inited = true;
    }

    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(real_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))))
        return false;

    IDXGIAdapter* adapter = nullptr;
    HRESULT hr = dxgi_dev->GetAdapter(&adapter);
    dxgi_dev->Release();
    if (FAILED(hr) || !adapter) return false;

    IDXGIFactory* factory = nullptr;
    hr = adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory));
    adapter->Release();
    if (FAILED(hr) || !factory) return false;

    // IDXGIFactory::CreateSwapChain is vtable slot 10
    void* p_create_sc = GetVTableSlot(factory, 10);
    if (MH_CreateHook(p_create_sc, &Hooked_CreateSwapChain,
                      reinterpret_cast<void**>(&g_orig_create_swapchain)) == MH_OK)
    {
        MH_EnableHook(p_create_sc);
    }

    // IDXGIFactory2::CreateSwapChainForHwnd is vtable slot 15
    IDXGIFactory2* factory2 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2)))) {
        void* p_create_sc_hwnd = GetVTableSlot(factory2, 15);
        if (MH_CreateHook(p_create_sc_hwnd, &Hooked_CreateSwapChainForHwnd,
                          reinterpret_cast<void**>(&g_orig_create_sc_for_hwnd)) == MH_OK)
        {
            MH_EnableHook(p_create_sc_hwnd);
        }
        factory2->Release();
    }

    factory->Release();
    g_factory_hooked = true;
    VSTC_LOG("Entry", "DXGI SwapChain creation hooks installed");
    return true;
}

void EnsureSwapChainPresentHooked(IDXGISwapChain* real_sc) {
    if (!real_sc) return;
    std::lock_guard lock(g_hook_mutex);
    if (g_present_hooked) return;
    if (!g_mh_inited && MH_Initialize() != MH_OK) return;
    g_mh_inited = true;

    // IDXGISwapChain::Present is vtable slot 8
    void* p_present = GetVTableSlot(real_sc, 8);
    if (MH_CreateHook(p_present, &Hooked_Present,
                      reinterpret_cast<void**>(&g_orig_present)) == MH_OK)
    {
        MH_EnableHook(p_present);
        g_present_hooked = true;
        VSTC_LOG("Entry", "Hooked IDXGISwapChain::Present");
    }
}

void EnsureSwapChainPresent1Hooked(IDXGISwapChain1* real_sc1) {
    if (!real_sc1) return;
    std::lock_guard lock(g_hook_mutex);
    if (g_present1_hooked) return;
    if (!g_mh_inited && MH_Initialize() != MH_OK) return;
    g_mh_inited = true;

    // IDXGISwapChain1::Present1 is vtable slot 22
    void* p_present1 = GetVTableSlot(real_sc1, 22);
    if (MH_CreateHook(p_present1, &Hooked_Present1,
                      reinterpret_cast<void**>(&g_orig_present1)) == MH_OK)
    {
        MH_EnableHook(p_present1);
        g_present1_hooked = true;
        VSTC_LOG("Entry", "Hooked IDXGISwapChain1::Present1");
    }
}

void RegisterPrimarySwapChain(IDXGISwapChain* real_sc) {
    g_primary_swapchain.store(real_sc, std::memory_order_release);
}

bool EnterPresentHookScope() noexcept {
    if (g_in_present_hook) return false;
    g_in_present_hook = true;
    return true;
}

void ExitPresentHookScope() noexcept {
    g_in_present_hook = false;
}

void RemoveDXGIHooks() {
    std::lock_guard lock(g_hook_mutex);
    g_primary_swapchain.store(nullptr, std::memory_order_release);
    if (g_mh_inited) {
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
        g_mh_inited       = false;
        g_factory_hooked  = false;
        g_present_hooked  = false;
        g_present1_hooked = false;
    }
}

void RearmCrashObserverVEH() noexcept {
    if (g_passthrough_only.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(g_veh_rearm_mutex);
    if (g_veh_handle) {
        ::RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
    g_veh_handle = ::AddVectoredExceptionHandler(1, VSTC_VectoredCrashHandler);
}

} // namespace vstc::entry

// ── Exported D3D11 Entry Points ───────────────────────────────────

extern "C" HRESULT WINAPI VSTC_D3D11CreateDevice(
    IDXGIAdapter*            pAdapter,
    D3D_DRIVER_TYPE          DriverType,
    HMODULE                  Software,
    UINT                     Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT                     FeatureLevels,
    UINT                     SDKVersion,
    ID3D11Device**           ppDevice,
    D3D_FEATURE_LEVEL*       pFeatureLevel,
    ID3D11DeviceContext**    ppImmediateContext)
{
    if (!vstc::entry::LoadRealD3D11())
        return E_FAIL;

    if (g_passthrough_only.load(std::memory_order_acquire)) {
        return g_real_create_device(
            pAdapter, DriverType, Software, Flags,
            pFeatureLevels, FeatureLevels, SDKVersion,
            ppDevice, pFeatureLevel, ppImmediateContext);
    }

    // Feature-level probe call (caller didn't ask for device/context)
    if (!ppDevice && !ppImmediateContext) {
        return g_real_create_device(
            pAdapter, DriverType, Software, Flags,
            pFeatureLevels, FeatureLevels, SDKVersion,
            nullptr, pFeatureLevel, nullptr);
    }

    const std::wstring caller_path = GetModulePathFromAddress(_ReturnAddress());
    const std::wstring caller_base = vstc::entry::ExtractLowerBasename(caller_path);
    const bool allow_primary = !vstc::entry::IsAuxiliaryCallerModuleName(caller_base);

    VSTC_LOG("Entry", "VSTC_D3D11CreateDevice(flags=0x%X, driver=%d, adapter=%p, outDev=%d, outCtx=%d, caller=%ls)",
             Flags, static_cast<int>(DriverType), pAdapter, ppDevice != nullptr, ppImmediateContext != nullptr,
             caller_base.empty() ? L"?" : caller_base.c_str());

    // WorkerThread creates tex_full/srv_full via free-threaded ID3D11Device.
    // Strip D3D11_CREATE_DEVICE_SINGLETHREADED so runtime synchronization is enabled.
    const UINT safe_flags = allow_primary ? (Flags & ~D3D11_CREATE_DEVICE_SINGLETHREADED) : Flags;

    ID3D11Device*        real_dev = nullptr;
    ID3D11DeviceContext* real_ctx = nullptr;
    const HRESULT hr = g_real_create_device(
        pAdapter, DriverType, Software, safe_flags,
        pFeatureLevels, FeatureLevels, SDKVersion,
        &real_dev, pFeatureLevel, &real_ctx);

    if (FAILED(hr) || !real_dev) {
        VSTC_WARN("Entry", "Real D3D11CreateDevice failed hr=0x%08X", hr);
        return hr;
    }

    InitCoreAndProxies(DriverType, Flags, allow_primary, caller_base, real_dev, real_ctx, ppDevice, ppImmediateContext);
    return hr;
}

extern "C" HRESULT WINAPI VSTC_D3D11CreateDeviceAndSwapChain(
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
    ID3D11DeviceContext**       ppImmediateContext)
{
    if (!vstc::entry::LoadRealD3D11() || !g_real_create_dev_swapchain)
        return E_FAIL;

    if (g_passthrough_only.load(std::memory_order_acquire)) {
        return g_real_create_dev_swapchain(
            pAdapter, DriverType, Software, Flags,
            pFeatureLevels, FeatureLevels, SDKVersion,
            pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    }

    if (!ppDevice && !ppImmediateContext && !ppSwapChain) {
        return g_real_create_dev_swapchain(
            pAdapter, DriverType, Software, Flags,
            pFeatureLevels, FeatureLevels, SDKVersion,
            pSwapChainDesc, nullptr, nullptr, pFeatureLevel, nullptr);
    }

    const std::wstring caller_path = GetModulePathFromAddress(_ReturnAddress());
    const std::wstring caller_base = vstc::entry::ExtractLowerBasename(caller_path);
    const bool allow_primary = !vstc::entry::IsAuxiliaryCallerModuleName(caller_base);

    VSTC_LOG("Entry", "VSTC_D3D11CreateDeviceAndSwapChain(flags=0x%X, driver=%d, adapter=%p, outSC=%d, outDev=%d, caller=%ls)",
             Flags, static_cast<int>(DriverType), pAdapter, ppSwapChain != nullptr, ppDevice != nullptr,
             caller_base.empty() ? L"?" : caller_base.c_str());

    const UINT safe_flags = allow_primary ? (Flags & ~D3D11_CREATE_DEVICE_SINGLETHREADED) : Flags;

    ID3D11Device*        real_dev = nullptr;
    ID3D11DeviceContext* real_ctx = nullptr;
    IDXGISwapChain*      real_sc  = nullptr;

    const HRESULT hr = g_real_create_dev_swapchain(
        pAdapter, DriverType, Software, safe_flags,
        pFeatureLevels, FeatureLevels, SDKVersion,
        pSwapChainDesc,
        ppSwapChain ? &real_sc : nullptr,
        &real_dev, pFeatureLevel, &real_ctx);

    if (FAILED(hr) || !real_dev) {
        VSTC_WARN("Entry", "Real D3D11CreateDeviceAndSwapChain failed hr=0x%08X", hr);
        return hr;
    }

    const bool wrapped = InitCoreAndProxies(
        DriverType, Flags, allow_primary, caller_base, real_dev, real_ctx, ppDevice, ppImmediateContext);

    if (ppSwapChain && real_sc) {
        if (wrapped && vstc::g_core) {
            vstc::entry::EnsureSwapChainPresentHooked(real_sc);
            *ppSwapChain = new vstc::SwapChainProxy(real_sc, vstc::g_core);
            real_sc->Release();
        } else {
            *ppSwapChain = real_sc;
        }
    } else if (real_sc) {
        real_sc->Release();
    }
    return hr;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        ::DisableThreadLibraryCalls(hModule);
        vstc::log::SetModuleHandle(hModule);

        wchar_t exe_path[MAX_PATH]{};
        const DWORD exe_len = ::GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        std::wstring allow_csv;
        wchar_t env_buf[512]{};
        const DWORD env_len = ::GetEnvironmentVariableW(L"VSTC_ALLOW_PROCESS", env_buf, 512);
        if (env_len > 0 && env_len < 512) {
            allow_csv.assign(env_buf, env_len);
        }

        const bool bypass = vstc::entry::ShouldBypassProcessName(
            (exe_len > 0 && exe_len < MAX_PATH) ? std::wstring_view(exe_path, exe_len) : std::wstring_view{},
            allow_csv);
        g_passthrough_only.store(bypass, std::memory_order_release);

        vstc::entry::LoadRealD3D11();
        if (!bypass) {
            g_veh_handle = ::AddVectoredExceptionHandler(1, VSTC_VectoredCrashHandler);
            g_prev_uef = ::SetUnhandledExceptionFilter(VSTC_UnhandledExceptionFilter);
            VSTC_LOG("DllMain", "d3d11.dll proxy attached (DCS-ready, VEH+UEF armed)");
        }
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH && lpReserved == nullptr) {
        if (!g_passthrough_only.load(std::memory_order_acquire)) {
            VSTC_LOG("DllMain", "d3d11.dll proxy detaching");
            {
                std::lock_guard lock(g_veh_rearm_mutex);
                if (g_veh_handle) {
                    ::RemoveVectoredExceptionHandler(g_veh_handle);
                    g_veh_handle = nullptr;
                }
            }
            ::SetUnhandledExceptionFilter(g_prev_uef);
        }
        vstc::entry::UnloadRealD3D11();
    }
    return TRUE;
}
