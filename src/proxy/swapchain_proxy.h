#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  IDXGISwapChain COM proxy wrapper
// ═══════════════════════════════════════════════════════════════════
//
//  Intercepts Present() to drive per-frame housekeeping:
//    1. Tick frame counter
//    2. VRAM query + LRU eviction
//    3. Drain completed upgrades (atomic SRV pointer swap)
//    4. Dispatch new upgrade requests
//    5. Tick deferred release queue
//    6. Telemetry logging
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cstdint>

#include <dxgi.h>

namespace vstc {

class VSTCCore;

class SwapChainProxy final : public IDXGISwapChain {
public:
    SwapChainProxy(IDXGISwapChain* real, VSTCCore* core);
    ~SwapChainProxy();

    IDXGISwapChain* Real() const noexcept { return real_; }

    // ═══════════════════════════════════════════════════════════════
    //  IUnknown
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG   STDMETHODCALLTYPE AddRef()  override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // ═══════════════════════════════════════════════════════════════
    //  IDXGIObject
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override {
        return real_->SetPrivateData(n, s, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* d) override {
        return real_->SetPrivateDataInterface(n, d);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override {
        return real_->GetPrivateData(n, s, d);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** o) override {
        return real_->GetParent(riid, o);
    }

    // ═══════════════════════════════════════════════════════════════
    //  IDXGIDeviceSubObject
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** o) override {
        return real_->GetDevice(riid, o);
    }

    // ═══════════════════════════════════════════════════════════════
    //  IDXGISwapChain  –  INTERCEPTED
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;

    // ═══════════════════════════════════════════════════════════════
    //  IDXGISwapChain  –  Forwarding
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT i, REFIID riid, void** o) override {
        return real_->GetBuffer(i, riid, o);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL f, IDXGIOutput* t) override {
        return real_->SetFullscreenState(f, t);
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* f, IDXGIOutput** t) override {
        return real_->GetFullscreenState(f, t);
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override {
        return real_->GetDesc(d);
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT c, UINT w, UINT h, DXGI_FORMAT f, UINT fl) override {
        return real_->ResizeBuffers(c, w, h, f, fl);
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* d) override {
        return real_->ResizeTarget(d);
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override {
        return real_->GetContainingOutput(o);
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override {
        return real_->GetFrameStatistics(s);
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* c) override {
        return real_->GetLastPresentCount(c);
    }

private:
    IDXGISwapChain*    real_;
    VSTCCore*          core_;
    std::atomic<ULONG> ref_count_{1};
};

} // namespace vstc
