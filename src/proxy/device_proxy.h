#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  ID3D11Device COM proxy wrapper
// ═══════════════════════════════════════════════════════════════════
//
//  Intercepts:
//    • CreateTexture2D       – gate managed textures, strip mip 0
//    • CreateShaderResourceView – track SRVs for managed textures
//
//  All other methods are pure forwarding to the real device.
//
//  ID3D11Device is FREE-THREADED by D3D11 spec, so our intercepted
//  methods must also be thread-safe.  CreateTexture2D acquires the
//  TextureRegistry lock (write-path); CreateShaderResourceView
//  inserts into the lock-free SRVMap.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <d3d11_4.h>

namespace vstc {

class VSTCCore;  // Forward – the global coordinator

class DeviceProxy final : public ID3D11Device5 {
public:
    DeviceProxy(ID3D11Device* real, VSTCCore* core);
    ~DeviceProxy();

    // ── Accessor ──────────────────────────────────────────────────
    ID3D11Device* Real() const noexcept { return real_; }
    VSTCCore*     Core() const noexcept { return core_; }

    // ═══════════════════════════════════════════════════════════════
    //  IUnknown
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG   STDMETHODCALLTYPE AddRef()  override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11Device  –  INTERCEPTED creation methods
    // ═══════════════════════════════════════════════════════════════

    HRESULT STDMETHODCALLTYPE CreateTexture2D(
        const D3D11_TEXTURE2D_DESC*           pDesc,
        const D3D11_SUBRESOURCE_DATA*         pInitialData,
        ID3D11Texture2D**                     ppTexture2D) override;

    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(
        ID3D11Resource*                           pResource,
        const D3D11_SHADER_RESOURCE_VIEW_DESC*    pDesc,
        ID3D11ShaderResourceView**                ppSRView) override;

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11Device  –  Pure forwarding
    // ═══════════════════════════════════════════════════════════════

    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* p, const D3D11_SUBRESOURCE_DATA* d, ID3D11Buffer** o) override {
        return real_->CreateBuffer(p, d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* p, const D3D11_SUBRESOURCE_DATA* d, ID3D11Texture1D** o) override {
        return real_->CreateTexture1D(p, d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* p, const D3D11_SUBRESOURCE_DATA* d, ID3D11Texture3D** o) override {
        return real_->CreateTexture3D(p, d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(
        ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* d, ID3D11UnorderedAccessView** o) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(
        ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* d, ID3D11RenderTargetView** o) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(
        ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* d, ID3D11DepthStencilView** o) override;
    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* d, UINT n, const void* bc, SIZE_T s, ID3D11InputLayout** o) override {
        return real_->CreateInputLayout(d, n, bc, s, o);
    }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* bc, SIZE_T s, ID3D11ClassLinkage* l, ID3D11VertexShader** o) override {
        return real_->CreateVertexShader(bc, s, l, o);
    }
    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* bc, SIZE_T s, ID3D11ClassLinkage* l, ID3D11GeometryShader** o) override {
        return real_->CreateGeometryShader(bc, s, l, o);
    }
    HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(
        const void* bc, SIZE_T s, const D3D11_SO_DECLARATION_ENTRY* e, UINT ne,
        const UINT* bs, UINT nb, UINT rs, ID3D11ClassLinkage* l, ID3D11GeometryShader** o) override {
        return real_->CreateGeometryShaderWithStreamOutput(bc, s, e, ne, bs, nb, rs, l, o);
    }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* bc, SIZE_T s, ID3D11ClassLinkage* l, ID3D11PixelShader** o) override {
        return real_->CreatePixelShader(bc, s, l, o);
    }
    HRESULT STDMETHODCALLTYPE CreateHullShader(const void* bc, SIZE_T s, ID3D11ClassLinkage* l, ID3D11HullShader** o) override {
        return real_->CreateHullShader(bc, s, l, o);
    }
    HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* bc, SIZE_T s, ID3D11ClassLinkage* l, ID3D11DomainShader** o) override {
        return real_->CreateDomainShader(bc, s, l, o);
    }
    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* bc, SIZE_T s, ID3D11ClassLinkage* l, ID3D11ComputeShader** o) override {
        return real_->CreateComputeShader(bc, s, l, o);
    }
    HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage** o) override {
        return real_->CreateClassLinkage(o);
    }
    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* d, ID3D11BlendState** o) override {
        return real_->CreateBlendState(d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* d, ID3D11DepthStencilState** o) override {
        return real_->CreateDepthStencilState(d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* d, ID3D11RasterizerState** o) override {
        return real_->CreateRasterizerState(d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* d, ID3D11SamplerState** o) override {
        return real_->CreateSamplerState(d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* d, ID3D11Query** o) override {
        return real_->CreateQuery(d, o);
    }
    HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* d, ID3D11Predicate** o) override {
        return real_->CreatePredicate(d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC* d, ID3D11Counter** o) override {
        return real_->CreateCounter(d, o);
    }
    HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT f, ID3D11DeviceContext** o) override;
    // ↑ Wraps deferred context in ContextProxy so worker-recorded draws unwrap SRVs.
    HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE h, REFIID iid, void** o) override {
        return real_->OpenSharedResource(h, iid, o);
    }
    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT f, UINT* o) override {
        return real_->CheckFormatSupport(f, o);
    }
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT f, UINT s, UINT* o) override {
        return real_->CheckMultisampleQualityLevels(f, s, o);
    }
    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* o) override {
        real_->CheckCounterInfo(o);
    }
    HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC* d, D3D11_COUNTER_TYPE* t,
        UINT* ac, LPSTR n, UINT* nl, LPSTR u, UINT* ul, LPSTR desc, UINT* dl) override {
        return real_->CheckCounter(d, t, ac, n, nl, u, ul, desc, dl);
    }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE f, void* s, UINT sz) override {
        return real_->CheckFeatureSupport(f, s, sz);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* sz, void* d) override {
        return real_->GetPrivateData(guid, sz, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT sz, const void* d) override {
        return real_->SetPrivateData(guid, sz, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* d) override {
        return real_->SetPrivateDataInterface(guid, d);
    }
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override {
        return real_->GetFeatureLevel();
    }
    UINT STDMETHODCALLTYPE GetCreationFlags() override {
        return real_->GetCreationFlags();
    }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override {
        return real_->GetDeviceRemovedReason();
    }
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** o) override;
    // ↑ Returns our wrapped context, NOT the real one.

    HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT f) override {
        return real_->SetExceptionMode(f);
    }
    UINT STDMETHODCALLTYPE GetExceptionMode() override {
        return real_->GetExceptionMode();
    }

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11Device1
    // ═══════════════════════════════════════════════════════════════
    void STDMETHODCALLTYPE GetImmediateContext1(ID3D11DeviceContext1** ppImmediateContext) override;
    HRESULT STDMETHODCALLTYPE CreateDeferredContext1(UINT ContextFlags, ID3D11DeviceContext1** ppDeferredContext) override;

    HRESULT STDMETHODCALLTYPE CreateBlendState1(const D3D11_BLEND_DESC1* pBlendStateDesc, ID3D11BlendState1** ppBlendState) override {
        return real1_ ? real1_->CreateBlendState1(pBlendStateDesc, ppBlendState) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState1(const D3D11_RASTERIZER_DESC1* pRasterizerDesc, ID3D11RasterizerState1** ppRasterizerState) override {
        return real1_ ? real1_->CreateRasterizerState1(pRasterizerDesc, ppRasterizerState) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE CreateDeviceContextState(
        UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels,
        UINT SDKVersion, REFIID EmulatedInterface, D3D_FEATURE_LEVEL* pChosenFeatureLevel,
        ID3DDeviceContextState** ppContextState) override
    {
        return real1_ ? real1_->CreateDeviceContextState(
            Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            EmulatedInterface, pChosenFeatureLevel, ppContextState) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OpenSharedResource1(HANDLE hResource, REFIID returnedInterface, void** ppResource) override {
        return real1_ ? real1_->OpenSharedResource1(hResource, returnedInterface, ppResource) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OpenSharedResourceByName(LPCWSTR lpName, DWORD dwDesiredAccess, REFIID returnedInterface, void** ppResource) override {
        return real1_ ? real1_->OpenSharedResourceByName(lpName, dwDesiredAccess, returnedInterface, ppResource) : E_NOINTERFACE;
    }

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11Device2
    // ═══════════════════════════════════════════════════════════════
    void STDMETHODCALLTYPE GetImmediateContext2(ID3D11DeviceContext2** ppImmediateContext) override;
    HRESULT STDMETHODCALLTYPE CreateDeferredContext2(UINT ContextFlags, ID3D11DeviceContext2** ppDeferredContext) override;
    void STDMETHODCALLTYPE GetResourceTiling(
        ID3D11Resource* pTiledResource, UINT* pNumTilesForEntireResource,
        D3D11_PACKED_MIP_DESC* pPackedMipDesc, D3D11_TILE_SHAPE* pStandardTileShapeForNonPackedMips,
        UINT* pNumSubresourceTilings, UINT FirstSubresourceTilingToGet,
        D3D11_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips) override;
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels1(
        DXGI_FORMAT Format, UINT SampleCount, UINT Flags, UINT* pNumQualityLevels) override
    {
        return real2_ ? real2_->CheckMultisampleQualityLevels1(Format, SampleCount, Flags, pNumQualityLevels) : E_NOINTERFACE;
    }

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11Device3
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE CreateTexture2D1(
        const D3D11_TEXTURE2D_DESC1* pDesc1,
        const D3D11_SUBRESOURCE_DATA* pInitialData,
        ID3D11Texture2D1** ppTexture2D) override;
    HRESULT STDMETHODCALLTYPE CreateTexture3D1(
        const D3D11_TEXTURE3D_DESC1* pDesc1,
        const D3D11_SUBRESOURCE_DATA* pInitialData,
        ID3D11Texture3D1** ppTexture3D) override
    {
        return real3_ ? real3_->CreateTexture3D1(pDesc1, pInitialData, ppTexture3D) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState2(
        const D3D11_RASTERIZER_DESC2* pRasterizerDesc,
        ID3D11RasterizerState2** ppRasterizerState) override
    {
        return real3_ ? real3_->CreateRasterizerState2(pRasterizerDesc, ppRasterizerState) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE CreateShaderResourceView1(
        ID3D11Resource* pResource,
        const D3D11_SHADER_RESOURCE_VIEW_DESC1* pDesc1,
        ID3D11ShaderResourceView1** ppSRView1) override;
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView1(
        ID3D11Resource* pResource,
        const D3D11_UNORDERED_ACCESS_VIEW_DESC1* pDesc1,
        ID3D11UnorderedAccessView1** ppUAView1) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView1(
        ID3D11Resource* pResource,
        const D3D11_RENDER_TARGET_VIEW_DESC1* pDesc1,
        ID3D11RenderTargetView1** ppRTView1) override;
    HRESULT STDMETHODCALLTYPE CreateQuery1(
        const D3D11_QUERY_DESC1* pQueryDesc1, ID3D11Query1** ppQuery1) override
    {
        return real3_ ? real3_->CreateQuery1(pQueryDesc1, ppQuery1) : E_NOINTERFACE;
    }
    void STDMETHODCALLTYPE GetImmediateContext3(ID3D11DeviceContext3** ppImmediateContext) override;
    HRESULT STDMETHODCALLTYPE CreateDeferredContext3(UINT ContextFlags, ID3D11DeviceContext3** ppDeferredContext) override;
    void STDMETHODCALLTYPE WriteToSubresource(
        ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox,
        const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch) override;
    void STDMETHODCALLTYPE ReadFromSubresource(
        void* pDstData, UINT DstRowPitch, UINT DstDepthPitch,
        ID3D11Resource* pSrcResource, UINT SrcSubresource, const D3D11_BOX* pSrcBox) override;

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11Device4 & ID3D11Device5
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE RegisterDeviceRemovedEvent(HANDLE hEvent, DWORD* pdwCookie) override {
        return real4_ ? real4_->RegisterDeviceRemovedEvent(hEvent, pdwCookie) : E_NOINTERFACE;
    }
    void STDMETHODCALLTYPE UnregisterDeviceRemoved(DWORD dwCookie) override {
        if (real4_) real4_->UnregisterDeviceRemoved(dwCookie);
    }
    HRESULT STDMETHODCALLTYPE OpenSharedFence(HANDLE hFence, REFIID ReturnedInterface, void** ppFence) override {
        return real5_ ? real5_->OpenSharedFence(hFence, ReturnedInterface, ppFence) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE CreateFence(UINT64 InitialValue, D3D11_FENCE_FLAG Flags, REFIID ReturnedInterface, void** ppFence) override {
        return real5_ ? real5_->CreateFence(InitialValue, Flags, ReturnedInterface, ppFence) : E_NOINTERFACE;
    }

private:
    HRESULT CreateManagedTexture2D(
        const D3D11_TEXTURE2D_DESC&   desc,
        const D3D11_SUBRESOURCE_DATA* pInitialData,
        class Texture2DProxy**        ppProxyOut,
        bool                          is_mip1 = false);

    ID3D11Device*      real_;
    ID3D11Device1*     real1_ = nullptr;
    ID3D11Device2*     real2_ = nullptr;
    ID3D11Device3*     real3_ = nullptr;
    ID3D11Device4*     real4_ = nullptr;
    ID3D11Device5*     real5_ = nullptr;
    VSTCCore*          core_;
    std::atomic<ULONG> ref_count_{1};
};

} // namespace vstc
