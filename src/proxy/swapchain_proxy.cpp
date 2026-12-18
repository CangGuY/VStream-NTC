// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  IDXGISwapChain COM proxy implementation
// ═══════════════════════════════════════════════════════════════════
#include "proxy/swapchain_proxy.h"

#include <dxgi1_5.h>

#include "core/vstc_core.h"
#include "core/vstc_log.h"
#include "entry/d3d11_proxy_entry.h"

namespace vstc {

SwapChainProxy::SwapChainProxy(IDXGISwapChain* real, VSTCCore* core)
    : real_(real)
    , core_(core)
{
    if (real_) {
        real_->AddRef();
        entry::RegisterPrimarySwapChain(real_);
    }
    if (core_) {
        core_->SetSwapChainProxy(this);
        core_->OnProxyCreated();
    }
}

SwapChainProxy::~SwapChainProxy() {
    if (core_) {
        if (core_->GetSwapChainProxy() == this)
            core_->SetSwapChainProxy(nullptr);
        core_->OnProxyDestroyed();
    }
    if (real_) {
        real_->Release();
        real_ = nullptr;
    }
}

HRESULT STDMETHODCALLTYPE SwapChainProxy::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;

    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain))
    {
        AddRef();
        *ppv = static_cast<IDXGISwapChain*>(this);
        return S_OK;
    }

    // If the engine requests IDXGISwapChain1..4 (e.g. Present / Present1 / GetCurrentBackBufferIndex),
    // ensure BOTH Present and Present1 are MinHook'd so OnPrePresent() still runs regardless of which
    // method the engine calls on the unwrapped IDXGISwapChain1..4 interface.
    if (riid == __uuidof(IDXGISwapChain1) ||
        riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) ||
        riid == __uuidof(IDXGISwapChain4))
    {
        const HRESULT hr = real_->QueryInterface(riid, ppv);
        if (SUCCEEDED(hr) && *ppv) {
            entry::EnsureSwapChainPresentHooked(real_);
            entry::EnsureSwapChainPresent1Hooked(static_cast<IDXGISwapChain1*>(*ppv));
        }
        return hr;
    }

    const HRESULT hr = real_->QueryInterface(riid, ppv);
    if (SUCCEEDED(hr)) {
        vstc::log::LogUnhandledIID("SwapChainProxy(fwd)", riid);
    }
    return hr;
}

ULONG STDMETHODCALLTYPE SwapChainProxy::AddRef() {
    return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE SwapChainProxy::Release() {
    const ULONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0)
        delete this;
    return c;
}

HRESULT STDMETHODCALLTYPE SwapChainProxy::Present(UINT SyncInterval, UINT Flags) {
    const bool entered = entry::EnterPresentHookScope();
    if (entered && core_) {
        core_->OnPrePresent();
    }
    const HRESULT hr = real_->Present(SyncInterval, Flags);
    if (entered) {
        entry::ExitPresentHookScope();
    }
    return hr;
}

} // namespace vstc
