// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  ID3D11Texture2D COM proxy implementation
// ═══════════════════════════════════════════════════════════════════
#include "proxy/texture2d_proxy.h"

#include "core/managed_texture.h"
#include "core/vstc_core.h"
#include "core/vstc_log.h"

namespace vstc {

HRESULT STDMETHODCALLTYPE Texture2DProxy::QueryInterface(REFIID riid, void** ppvObject) {
    if (!ppvObject) return E_POINTER;

    if (riid == __uuidof(IUnknown)          ||
        riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11Resource)    ||
        riid == __uuidof(ID3D11Texture2D)   ||
        riid == __uuidof(ID3D11Texture2D1))
    {
        AddRef();
        *ppvObject = static_cast<ID3D11Texture2D1*>(this);
        return S_OK;
    }

    if (riid == IID_IVSTCManaged) {
        *ppvObject = managed_;
        return S_OK;
    }

    vstc::log::LogUnhandledIID("Texture2DProxy", riid);
    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

Texture2DProxy::Texture2DProxy(
    ManagedTexture* managed, ID3D11Device* wrapped_device, VSTCCore* core)
    : managed_(managed)
    , wrapped_device_(wrapped_device)
    , core_(core)
{
    if (wrapped_device_)
        wrapped_device_->AddRef();
}

void STDMETHODCALLTYPE Texture2DProxy::GetDesc(D3D11_TEXTURE2D_DESC* pDesc) {
    if (pDesc && managed_) {
        *pDesc = managed_->original_desc;
    }
}

void STDMETHODCALLTYPE Texture2DProxy::GetDesc1(D3D11_TEXTURE2D_DESC1* pDesc) {
    if (pDesc && managed_) {
        const auto& d = managed_->original_desc;
        pDesc->Width          = d.Width;
        pDesc->Height         = d.Height;
        pDesc->MipLevels      = d.MipLevels;
        pDesc->ArraySize      = d.ArraySize;
        pDesc->Format         = d.Format;
        pDesc->SampleDesc     = d.SampleDesc;
        pDesc->Usage          = d.Usage;
        pDesc->BindFlags      = d.BindFlags;
        pDesc->CPUAccessFlags = d.CPUAccessFlags;
        pDesc->MiscFlags      = d.MiscFlags;
        pDesc->TextureLayout  = D3D11_TEXTURE_LAYOUT_UNDEFINED;
    }
}

ID3D11Texture2D* Texture2DProxy::GetActiveReal() const noexcept {
    if (!managed_) return nullptr;
    auto* tf = managed_->tex_full.load(std::memory_order_acquire);
    return tf ? tf : managed_->tex_low;
}

ID3D11Texture2D* Texture2DProxy::GetTexLow() const noexcept {
    return managed_ ? managed_->tex_low : nullptr;
}

void Texture2DProxy::OnZeroRefCount() {
    ID3D11Device* dev = wrapped_device_;
    if (core_) {
        core_->Registry().Unregister(this);
        core_->ReleaseManagedRef(managed_);
    }
    managed_        = nullptr;
    wrapped_device_ = nullptr;
    delete this;
    if (dev) dev->Release();
}

} // namespace vstc
