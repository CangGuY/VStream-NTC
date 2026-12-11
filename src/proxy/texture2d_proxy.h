#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  ID3D11Texture2D COM proxy wrapper
// ═══════════════════════════════════════════════════════════════════
//
//  Wraps a managed texture's real tex_low and presents the ORIGINAL
//  texture description to the game.  This solves the core problem:
//
//    ┌──────────────────────────────────────────────────┐
//    │  Game calls CreateTexture2D(2048×2048, 12 mips)  │
//    │  We create tex_low = 1024×1024, 11 mips          │
//    │  Game receives Texture2DProxy* (looks like 2048²) │
//    │  GetDesc() → returns original 2048² desc         │
//    │  Pointer identity: stable wrapper address        │
//    └──────────────────────────────────────────────────┘
//
//  The game always holds THIS proxy pointer.  It never sees tex_low
//  or tex_full directly.  Since each managed texture has exactly one
//  proxy, COM pointer identity (ptr == ptr) is preserved.
//
//  QueryInterface / AddRef / Release follow strict COM rules:
//    • QI for IID_IUnknown, IID_ID3D11Resource, IID_ID3D11Texture2D
//      all return `this` with an AddRef.
//    • QI for our private IID_IVSTCManaged returns ManagedTexture*
//      (no AddRef – internal use only).
//    • QI for anything else is forwarded to the real texture.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cstdint>

#include <d3d11_3.h>

namespace vstc {

class VSTCCore;
struct ManagedTexture;

// Private GUID for internal managed-texture detection.
// {7E5A3C01-F2D4-4B89-A1C6-3D8E0F9B2A74}
static const GUID IID_IVSTCManaged = {
    0x7e5a3c01, 0xf2d4, 0x4b89,
    { 0xa1, 0xc6, 0x3d, 0x8e, 0x0f, 0x9b, 0x2a, 0x74 }
};

class Texture2DProxy final : public ID3D11Texture2D1 {
public:
    Texture2DProxy(ManagedTexture* managed, ID3D11Device* wrapped_device, VSTCCore* core);
    ~Texture2DProxy() = default;

    // ── IUnknown ──────────────────────────────────────────────────

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            // Note: destruction of the proxy does NOT release the
            // underlying tex_low/tex_full – that's owned by the
            // TextureRegistry and cleaned up there.
            OnZeroRefCount();
        }
        return count;
    }

    // ── ID3D11DeviceChild ─────────────────────────────────────────

    void STDMETHODCALLTYPE GetDevice(ID3D11Device** ppDevice) override {
        // Return our wrapped device, not the real one.
        if (ppDevice) {
            wrapped_device_->AddRef();
            *ppDevice = wrapped_device_;
        }
    }

    // Route SetPrivateData / GetPrivateData strictly to tex_low so debug
    // names and engine private data persist across Cold/Hot transitions.
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData) override {
        return GetTexLow()->GetPrivateData(guid, pDataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void* pData) override {
        return GetTexLow()->SetPrivateData(guid, DataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* pData) override {
        return GetTexLow()->SetPrivateDataInterface(guid, pData);
    }

    // ── ID3D11Resource ────────────────────────────────────────────

    void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION* pResourceDimension) override {
        if (pResourceDimension)
            *pResourceDimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
    }

    void STDMETHODCALLTYPE SetEvictionPriority(UINT EvictionPriority) override {
        GetActiveReal()->SetEvictionPriority(EvictionPriority);
    }

    UINT STDMETHODCALLTYPE GetEvictionPriority() override {
        return GetActiveReal()->GetEvictionPriority();
    }

    // ── ID3D11Texture2D / ID3D11Texture2D1 ────────────────────────

    void STDMETHODCALLTYPE GetDesc(D3D11_TEXTURE2D_DESC* pDesc) override;
    void STDMETHODCALLTYPE GetDesc1(D3D11_TEXTURE2D_DESC1* pDesc) override;

    // ── Accessors ─────────────────────────────────────────────────

    ManagedTexture*  GetManaged()     const noexcept { return managed_; }
    ID3D11Texture2D* GetActiveReal()  const noexcept;
    ID3D11Texture2D* GetTexLow()      const noexcept;

private:
    // Called when refcount hits zero.
    // Unregisters from TextureRegistry, etc.
    void OnZeroRefCount();

    ManagedTexture*       managed_        = nullptr;
    ID3D11Device*         wrapped_device_ = nullptr;
    VSTCCore*             core_           = nullptr;
    std::atomic<ULONG>    ref_count_      {1};
};

} // namespace vstc
