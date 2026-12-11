#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  ID3D11DeviceContext COM proxy wrapper
// ═══════════════════════════════════════════════════════════════════
//
//  This is the PERFORMANCE-CRITICAL proxy.  It sits on every draw
//  call and resource-binding call the game makes.
//
//  ┌─────────────────────────────────────────────────────────────┐
//  │  INTERCEPTED (non-trivial logic):                          │
//  │    • PSSetShaderResources   – hot path: lock-free SRV swap │
//  │    • VSSetShaderResources   – same                         │
//  │    • GSSetShaderResources   – same                         │
//  │    • HSSetShaderResources   – same                         │
//  │    • DSSetShaderResources   – same                         │
//  │    • CSSetShaderResources   – same                         │
//  │    • UpdateSubresource      – capture mip0 writes          │
//  │    • CopySubresourceRegion  – capture mip0 writes          │
//  │    • CopyResource           – capture full resource copy   │
//  │    • Map / Unmap            – detect staging texture writes │
//  └─────────────────────────────────────────────────────────────┘
//
//  All other methods (~80) are inline single-instruction forwards.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cstdint>

#include <d3d11_4.h>

namespace vstc {

class VSTCCore;

class ContextProxy final : public ID3D11DeviceContext4 {
public:
    ContextProxy(ID3D11DeviceContext* real, VSTCCore* core);
    ~ContextProxy();

    ID3D11DeviceContext* Real()        const noexcept { return real_; }
    bool                 IsImmediate() const noexcept { return is_immediate_; }

    // ═══════════════════════════════════════════════════════════════
    //  IUnknown
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG   STDMETHODCALLTYPE AddRef()  override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11DeviceChild
    // ═══════════════════════════════════════════════════════════════
    void    STDMETHODCALLTYPE GetDevice(ID3D11Device** ppDevice) override;
    // ↑ Returns our wrapped DeviceProxy, NOT the real device.

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* s, void* d) override {
        return real_->GetPrivateData(g, s, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT s, const void* d) override {
        return real_->SetPrivateData(g, s, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override {
        return real_->SetPrivateDataInterface(g, d);
    }

    // ═══════════════════════════════════════════════════════════════
    //  INTERCEPTED METHODS – SetShaderResources (hot path)
    // ═══════════════════════════════════════════════════════════════
    //
    //  All six shader stages share a single implementation template:
    //    1. For each SRV in the array, probe the lock-free SRVMap.
    //    2. If managed → update last_used_frame (relaxed atomic store),
    //       replace with active_srv, possibly enqueue upgrade request.
    //    3. Forward the (possibly modified) array to the real context.
    //
    //  These are declared here and implemented out-of-line in the
    //  .cpp to keep the header readable.

    void STDMETHODCALLTYPE PSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) override;
    void STDMETHODCALLTYPE VSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) override;
    void STDMETHODCALLTYPE GSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) override;
    void STDMETHODCALLTYPE HSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) override;
    void STDMETHODCALLTYPE DSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) override;
    void STDMETHODCALLTYPE CSSetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView* const* pp) override;

    // ═══════════════════════════════════════════════════════════════
    //  INTERCEPTED METHODS – Resource copy / update
    // ═══════════════════════════════════════════════════════════════

    void STDMETHODCALLTYPE UpdateSubresource(
        ID3D11Resource* dst, UINT sub, const D3D11_BOX* box,
        const void* data, UINT row, UINT depth) override;

    void STDMETHODCALLTYPE CopySubresourceRegion(
        ID3D11Resource* dst, UINT dsub, UINT dx, UINT dy, UINT dz,
        ID3D11Resource* src, UINT ssub, const D3D11_BOX* box) override;

    void STDMETHODCALLTYPE CopyResource(
        ID3D11Resource* dst, ID3D11Resource* src) override;

    HRESULT STDMETHODCALLTYPE Map(
        ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
        D3D11_MAPPED_SUBRESOURCE* mapped) override;

    void STDMETHODCALLTYPE Unmap(
        ID3D11Resource* r, UINT sub) override;

    // ═══════════════════════════════════════════════════════════════
    //  FORWARDING METHODS  –  Inline single-call passthrough
    // ═══════════════════════════════════════════════════════════════

    // ── Shader binding ────────────────────────────────────────────
    void STDMETHODCALLTYPE VSSetConstantBuffers(UINT s, UINT n, ID3D11Buffer* const* pp) override {
        real_->VSSetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE PSSetShader(ID3D11PixelShader* ps, ID3D11ClassInstance* const* ci, UINT nc) override {
        real_->PSSetShader(ps, ci, nc);
    }
    void STDMETHODCALLTYPE PSSetSamplers(UINT s, UINT n, ID3D11SamplerState* const* pp) override {
        real_->PSSetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE VSSetShader(ID3D11VertexShader* vs, ID3D11ClassInstance* const* ci, UINT nc) override {
        real_->VSSetShader(vs, ci, nc);
    }
    void STDMETHODCALLTYPE PSSetConstantBuffers(UINT s, UINT n, ID3D11Buffer* const* pp) override {
        real_->PSSetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE GSSetConstantBuffers(UINT s, UINT n, ID3D11Buffer* const* pp) override {
        real_->GSSetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE GSSetShader(ID3D11GeometryShader* gs, ID3D11ClassInstance* const* ci, UINT nc) override {
        real_->GSSetShader(gs, ci, nc);
    }
    void STDMETHODCALLTYPE GSSetSamplers(UINT s, UINT n, ID3D11SamplerState* const* pp) override {
        real_->GSSetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE VSSetSamplers(UINT s, UINT n, ID3D11SamplerState* const* pp) override {
        real_->VSSetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE HSSetShader(ID3D11HullShader* hs, ID3D11ClassInstance* const* ci, UINT nc) override {
        real_->HSSetShader(hs, ci, nc);
    }
    void STDMETHODCALLTYPE HSSetSamplers(UINT s, UINT n, ID3D11SamplerState* const* pp) override {
        real_->HSSetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE HSSetConstantBuffers(UINT s, UINT n, ID3D11Buffer* const* pp) override {
        real_->HSSetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE DSSetShader(ID3D11DomainShader* ds, ID3D11ClassInstance* const* ci, UINT nc) override {
        real_->DSSetShader(ds, ci, nc);
    }
    void STDMETHODCALLTYPE DSSetSamplers(UINT s, UINT n, ID3D11SamplerState* const* pp) override {
        real_->DSSetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE DSSetConstantBuffers(UINT s, UINT n, ID3D11Buffer* const* pp) override {
        real_->DSSetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE CSSetUnorderedAccessViews(UINT s, UINT n, ID3D11UnorderedAccessView* const* pp, const UINT* ic) override {
        real_->CSSetUnorderedAccessViews(s, n, pp, ic);
    }
    void STDMETHODCALLTYPE CSSetShader(ID3D11ComputeShader* cs, ID3D11ClassInstance* const* ci, UINT nc) override {
        real_->CSSetShader(cs, ci, nc);
    }
    void STDMETHODCALLTYPE CSSetSamplers(UINT s, UINT n, ID3D11SamplerState* const* pp) override {
        real_->CSSetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE CSSetConstantBuffers(UINT s, UINT n, ID3D11Buffer* const* pp) override {
        real_->CSSetConstantBuffers(s, n, pp);
    }

    // ── Draw calls ────────────────────────────────────────────────
    void STDMETHODCALLTYPE DrawIndexed(UINT ic, UINT si, INT bv) override {
        real_->DrawIndexed(ic, si, bv);
    }
    void STDMETHODCALLTYPE Draw(UINT vc, UINT sv) override {
        real_->Draw(vc, sv);
    }
    void STDMETHODCALLTYPE DrawIndexedInstanced(UINT icpi, UINT ic, UINT si, INT bv, UINT si2) override {
        real_->DrawIndexedInstanced(icpi, ic, si, bv, si2);
    }
    void STDMETHODCALLTYPE DrawInstanced(UINT vcpi, UINT ic, UINT sv, UINT si) override {
        real_->DrawInstanced(vcpi, ic, sv, si);
    }
    void STDMETHODCALLTYPE DrawAuto() override {
        real_->DrawAuto();
    }
    void STDMETHODCALLTYPE DrawIndexedInstancedIndirect(ID3D11Buffer* b, UINT o) override {
        real_->DrawIndexedInstancedIndirect(b, o);
    }
    void STDMETHODCALLTYPE DrawInstancedIndirect(ID3D11Buffer* b, UINT o) override {
        real_->DrawInstancedIndirect(b, o);
    }
    void STDMETHODCALLTYPE Dispatch(UINT x, UINT y, UINT z) override {
        real_->Dispatch(x, y, z);
    }
    void STDMETHODCALLTYPE DispatchIndirect(ID3D11Buffer* b, UINT o) override {
        real_->DispatchIndirect(b, o);
    }

    // ── Input Assembler ───────────────────────────────────────────
    void STDMETHODCALLTYPE IASetInputLayout(ID3D11InputLayout* il) override {
        real_->IASetInputLayout(il);
    }
    void STDMETHODCALLTYPE IASetVertexBuffers(UINT s, UINT n, ID3D11Buffer* const* pp, const UINT* st, const UINT* of) override {
        real_->IASetVertexBuffers(s, n, pp, st, of);
    }
    void STDMETHODCALLTYPE IASetIndexBuffer(ID3D11Buffer* b, DXGI_FORMAT f, UINT o) override {
        real_->IASetIndexBuffer(b, f, o);
    }
    void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY t) override {
        real_->IASetPrimitiveTopology(t);
    }

    // ── Output Merger ─────────────────────────────────────────────
    void STDMETHODCALLTYPE OMSetRenderTargets(UINT n, ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* ds) override {
        real_->OMSetRenderTargets(n, rt, ds);
    }
    void STDMETHODCALLTYPE OMSetRenderTargetsAndUnorderedAccessViews(
        UINT nr, ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* ds,
        UINT us, UINT nu, ID3D11UnorderedAccessView* const* ua, const UINT* ic) override {
        real_->OMSetRenderTargetsAndUnorderedAccessViews(nr, rt, ds, us, nu, ua, ic);
    }
    void STDMETHODCALLTYPE OMSetBlendState(ID3D11BlendState* bs, const FLOAT bf[4], UINT sm) override {
        real_->OMSetBlendState(bs, bf, sm);
    }
    void STDMETHODCALLTYPE OMSetDepthStencilState(ID3D11DepthStencilState* ds, UINT sr) override {
        real_->OMSetDepthStencilState(ds, sr);
    }

    // ── Stream Output ─────────────────────────────────────────────
    void STDMETHODCALLTYPE SOSetTargets(UINT n, ID3D11Buffer* const* pp, const UINT* of) override {
        real_->SOSetTargets(n, pp, of);
    }

    // ── Rasterizer ────────────────────────────────────────────────
    void STDMETHODCALLTYPE RSSetState(ID3D11RasterizerState* rs) override {
        real_->RSSetState(rs);
    }
    void STDMETHODCALLTYPE RSSetViewports(UINT n, const D3D11_VIEWPORT* vp) override {
        real_->RSSetViewports(n, vp);
    }
    void STDMETHODCALLTYPE RSSetScissorRects(UINT n, const D3D11_RECT* r) override {
        real_->RSSetScissorRects(n, r);
    }

    // ── Resource operations (non-intercepted) ─────────────────────
    void STDMETHODCALLTYPE CopyStructureCount(ID3D11Buffer* b, UINT o, ID3D11UnorderedAccessView* u) override {
        real_->CopyStructureCount(b, o, u);
    }
    void STDMETHODCALLTYPE ClearRenderTargetView(ID3D11RenderTargetView* rt, const FLOAT c[4]) override {
        real_->ClearRenderTargetView(rt, c);
    }
    void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView* u, const UINT v[4]) override {
        real_->ClearUnorderedAccessViewUint(u, v);
    }
    void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView* u, const FLOAT v[4]) override {
        real_->ClearUnorderedAccessViewFloat(u, v);
    }
    void STDMETHODCALLTYPE ClearDepthStencilView(ID3D11DepthStencilView* ds, UINT f, FLOAT d, UINT8 s) override {
        real_->ClearDepthStencilView(ds, f, d, s);
    }
    void STDMETHODCALLTYPE GenerateMips(ID3D11ShaderResourceView* srv) override {
        real_->GenerateMips(srv);
    }
    void STDMETHODCALLTYPE SetResourceMinLOD(ID3D11Resource* r, FLOAT lod) override;
    FLOAT STDMETHODCALLTYPE GetResourceMinLOD(ID3D11Resource* r) override;
    void STDMETHODCALLTYPE ResolveSubresource(ID3D11Resource* d, UINT ds, ID3D11Resource* s, UINT ss, DXGI_FORMAT f) override;

    // ── Async / Predication ───────────────────────────────────────
    void    STDMETHODCALLTYPE Begin(ID3D11Asynchronous* a) override { real_->Begin(a); }
    void    STDMETHODCALLTYPE End(ID3D11Asynchronous* a)   override { real_->End(a); }
    HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous* a, void* d, UINT s, UINT f) override {
        return real_->GetData(a, d, s, f);
    }
    void STDMETHODCALLTYPE SetPredication(ID3D11Predicate* p, BOOL v) override {
        real_->SetPredication(p, v);
    }

    // ── Command list / State ──────────────────────────────────────
    void STDMETHODCALLTYPE ExecuteCommandList(ID3D11CommandList* cl, BOOL rs) override;
    HRESULT STDMETHODCALLTYPE FinishCommandList(BOOL rd, ID3D11CommandList** cl) override;
    void STDMETHODCALLTYPE ClearState() override;
    void STDMETHODCALLTYPE Flush()      override { real_->Flush(); }
    D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE GetType()         override { return real_->GetType(); }
    UINT                      STDMETHODCALLTYPE GetContextFlags() override { return real_->GetContextFlags(); }

    // ═══════════════════════════════════════════════════════════════
    //  Getter forwarding  (PS / VS / GS / HS / DS / CS / IA / OM / RS / SO)
    // ═══════════════════════════════════════════════════════════════

    void STDMETHODCALLTYPE VSGetConstantBuffers(UINT s, UINT n, ID3D11Buffer** pp) override {
        real_->VSGetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE PSGetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView** pp) override {
        real_->PSGetShaderResources(s, n, pp);
    }
    void STDMETHODCALLTYPE PSGetShader(ID3D11PixelShader** ps, ID3D11ClassInstance** ci, UINT* nc) override {
        real_->PSGetShader(ps, ci, nc);
    }
    void STDMETHODCALLTYPE PSGetSamplers(UINT s, UINT n, ID3D11SamplerState** pp) override {
        real_->PSGetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE VSGetShader(ID3D11VertexShader** vs, ID3D11ClassInstance** ci, UINT* nc) override {
        real_->VSGetShader(vs, ci, nc);
    }
    void STDMETHODCALLTYPE VSGetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView** pp) override {
        real_->VSGetShaderResources(s, n, pp);
    }
    void STDMETHODCALLTYPE VSGetSamplers(UINT s, UINT n, ID3D11SamplerState** pp) override {
        real_->VSGetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE GSGetConstantBuffers(UINT s, UINT n, ID3D11Buffer** pp) override {
        real_->GSGetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE GSGetShader(ID3D11GeometryShader** gs, ID3D11ClassInstance** ci, UINT* nc) override {
        real_->GSGetShader(gs, ci, nc);
    }
    void STDMETHODCALLTYPE GSGetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView** pp) override {
        real_->GSGetShaderResources(s, n, pp);
    }
    void STDMETHODCALLTYPE GSGetSamplers(UINT s, UINT n, ID3D11SamplerState** pp) override {
        real_->GSGetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY* t) override {
        real_->IAGetPrimitiveTopology(t);
    }
    void STDMETHODCALLTYPE IAGetVertexBuffers(UINT s, UINT n, ID3D11Buffer** pp, UINT* st, UINT* of) override {
        real_->IAGetVertexBuffers(s, n, pp, st, of);
    }
    void STDMETHODCALLTYPE IAGetIndexBuffer(ID3D11Buffer** b, DXGI_FORMAT* f, UINT* o) override {
        real_->IAGetIndexBuffer(b, f, o);
    }
    void STDMETHODCALLTYPE IAGetInputLayout(ID3D11InputLayout** il) override {
        real_->IAGetInputLayout(il);
    }
    void STDMETHODCALLTYPE GetPredication(ID3D11Predicate** p, BOOL* v) override {
        real_->GetPredication(p, v);
    }
    void STDMETHODCALLTYPE OMGetRenderTargets(UINT n, ID3D11RenderTargetView** rt, ID3D11DepthStencilView** ds) override {
        real_->OMGetRenderTargets(n, rt, ds);
    }
    void STDMETHODCALLTYPE OMGetRenderTargetsAndUnorderedAccessViews(
        UINT nr, ID3D11RenderTargetView** rt, ID3D11DepthStencilView** ds,
        UINT us, UINT nu, ID3D11UnorderedAccessView** ua) override {
        real_->OMGetRenderTargetsAndUnorderedAccessViews(nr, rt, ds, us, nu, ua);
    }
    void STDMETHODCALLTYPE OMGetBlendState(ID3D11BlendState** bs, FLOAT bf[4], UINT* sm) override {
        real_->OMGetBlendState(bs, bf, sm);
    }
    void STDMETHODCALLTYPE OMGetDepthStencilState(ID3D11DepthStencilState** ds, UINT* sr) override {
        real_->OMGetDepthStencilState(ds, sr);
    }
    void STDMETHODCALLTYPE SOGetTargets(UINT n, ID3D11Buffer** pp) override {
        real_->SOGetTargets(n, pp);
    }
    void STDMETHODCALLTYPE RSGetState(ID3D11RasterizerState** rs) override {
        real_->RSGetState(rs);
    }
    void STDMETHODCALLTYPE RSGetViewports(UINT* n, D3D11_VIEWPORT* vp) override {
        real_->RSGetViewports(n, vp);
    }
    void STDMETHODCALLTYPE RSGetScissorRects(UINT* n, D3D11_RECT* r) override {
        real_->RSGetScissorRects(n, r);
    }
    void STDMETHODCALLTYPE HSGetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView** pp) override {
        real_->HSGetShaderResources(s, n, pp);
    }
    void STDMETHODCALLTYPE HSGetShader(ID3D11HullShader** hs, ID3D11ClassInstance** ci, UINT* nc) override {
        real_->HSGetShader(hs, ci, nc);
    }
    void STDMETHODCALLTYPE HSGetSamplers(UINT s, UINT n, ID3D11SamplerState** pp) override {
        real_->HSGetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE HSGetConstantBuffers(UINT s, UINT n, ID3D11Buffer** pp) override {
        real_->HSGetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE DSGetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView** pp) override {
        real_->DSGetShaderResources(s, n, pp);
    }
    void STDMETHODCALLTYPE DSGetShader(ID3D11DomainShader** ds, ID3D11ClassInstance** ci, UINT* nc) override {
        real_->DSGetShader(ds, ci, nc);
    }
    void STDMETHODCALLTYPE DSGetSamplers(UINT s, UINT n, ID3D11SamplerState** pp) override {
        real_->DSGetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE DSGetConstantBuffers(UINT s, UINT n, ID3D11Buffer** pp) override {
        real_->DSGetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE CSGetShaderResources(UINT s, UINT n, ID3D11ShaderResourceView** pp) override {
        real_->CSGetShaderResources(s, n, pp);
    }
    void STDMETHODCALLTYPE CSGetUnorderedAccessViews(UINT s, UINT n, ID3D11UnorderedAccessView** pp) override {
        real_->CSGetUnorderedAccessViews(s, n, pp);
    }
    void STDMETHODCALLTYPE CSGetShader(ID3D11ComputeShader** cs, ID3D11ClassInstance** ci, UINT* nc) override {
        real_->CSGetShader(cs, ci, nc);
    }
    void STDMETHODCALLTYPE CSGetSamplers(UINT s, UINT n, ID3D11SamplerState** pp) override {
        real_->CSGetSamplers(s, n, pp);
    }
    void STDMETHODCALLTYPE CSGetConstantBuffers(UINT s, UINT n, ID3D11Buffer** pp) override {
        real_->CSGetConstantBuffers(s, n, pp);
    }
    void STDMETHODCALLTYPE PSGetConstantBuffers(UINT s, UINT n, ID3D11Buffer** pp) override {
        real_->PSGetConstantBuffers(s, n, pp);
    }

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11DeviceContext1
    // ═══════════════════════════════════════════════════════════════
    void STDMETHODCALLTYPE CopySubresourceRegion1(
        ID3D11Resource* pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ,
        ID3D11Resource* pSrcResource, UINT SrcSubresource, const D3D11_BOX* pSrcBox,
        UINT CopyFlags) override;

    void STDMETHODCALLTYPE UpdateSubresource1(
        ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox,
        const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch,
        UINT CopyFlags) override;

    void STDMETHODCALLTYPE DiscardResource(ID3D11Resource* pResource) override;
    void STDMETHODCALLTYPE DiscardView(ID3D11View* pResourceView) override {
        if (real1_) real1_->DiscardView(pResourceView);
    }
    void STDMETHODCALLTYPE VSSetConstantBuffers1(UINT s, UINT n, ID3D11Buffer* const* pp, const UINT* fc, const UINT* nc) override {
        if (real1_) real1_->VSSetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE HSSetConstantBuffers1(UINT s, UINT n, ID3D11Buffer* const* pp, const UINT* fc, const UINT* nc) override {
        if (real1_) real1_->HSSetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE DSSetConstantBuffers1(UINT s, UINT n, ID3D11Buffer* const* pp, const UINT* fc, const UINT* nc) override {
        if (real1_) real1_->DSSetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE GSSetConstantBuffers1(UINT s, UINT n, ID3D11Buffer* const* pp, const UINT* fc, const UINT* nc) override {
        if (real1_) real1_->GSSetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE PSSetConstantBuffers1(UINT s, UINT n, ID3D11Buffer* const* pp, const UINT* fc, const UINT* nc) override {
        if (real1_) real1_->PSSetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE CSSetConstantBuffers1(UINT s, UINT n, ID3D11Buffer* const* pp, const UINT* fc, const UINT* nc) override {
        if (real1_) real1_->CSSetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE VSGetConstantBuffers1(UINT s, UINT n, ID3D11Buffer** pp, UINT* fc, UINT* nc) override {
        if (real1_) real1_->VSGetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE HSGetConstantBuffers1(UINT s, UINT n, ID3D11Buffer** pp, UINT* fc, UINT* nc) override {
        if (real1_) real1_->HSGetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE DSGetConstantBuffers1(UINT s, UINT n, ID3D11Buffer** pp, UINT* fc, UINT* nc) override {
        if (real1_) real1_->DSGetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE GSGetConstantBuffers1(UINT s, UINT n, ID3D11Buffer** pp, UINT* fc, UINT* nc) override {
        if (real1_) real1_->GSGetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE PSGetConstantBuffers1(UINT s, UINT n, ID3D11Buffer** pp, UINT* fc, UINT* nc) override {
        if (real1_) real1_->PSGetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE CSGetConstantBuffers1(UINT s, UINT n, ID3D11Buffer** pp, UINT* fc, UINT* nc) override {
        if (real1_) real1_->CSGetConstantBuffers1(s, n, pp, fc, nc);
    }
    void STDMETHODCALLTYPE SwapDeviceContextState(ID3DDeviceContextState* pState, ID3DDeviceContextState** ppPreviousState) override {
        if (real1_) real1_->SwapDeviceContextState(pState, ppPreviousState);
    }
    void STDMETHODCALLTYPE ClearView(ID3D11View* pView, const FLOAT Color[4], const D3D11_RECT* pRect, UINT NumRects) override {
        if (real1_) real1_->ClearView(pView, Color, pRect, NumRects);
    }
    void STDMETHODCALLTYPE DiscardView1(ID3D11View* pResourceView, const D3D11_RECT* pRects, UINT NumRects) override {
        if (real1_) real1_->DiscardView1(pResourceView, pRects, NumRects);
    }

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11DeviceContext2
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE UpdateTileMappings(
        ID3D11Resource*                        pTiledResource,
        UINT                                   NumTiledResourceRegions,
        const D3D11_TILED_RESOURCE_COORDINATE* pTiledResourceRegionStartCoordinates,
        const D3D11_TILE_REGION_SIZE*          pTiledResourceRegionSizes,
        ID3D11Buffer*                          pTilePool,
        UINT                                   NumRanges,
        const UINT*                            pRangeFlags,
        const UINT*                            pTilePoolStartOffsets,
        const UINT*                            pRangeTileCounts,
        UINT                                   Flags) override;
    HRESULT STDMETHODCALLTYPE CopyTileMappings(
        ID3D11Resource*                        pDestTiledResource,
        const D3D11_TILED_RESOURCE_COORDINATE* pDestRegionStartCoordinate,
        ID3D11Resource*                        pSourceTiledResource,
        const D3D11_TILED_RESOURCE_COORDINATE* pSourceRegionStartCoordinate,
        const D3D11_TILE_REGION_SIZE*          pTileRegionSize,
        UINT                                   Flags) override;
    void STDMETHODCALLTYPE CopyTiles(
        ID3D11Resource*                        pTiledResource,
        const D3D11_TILED_RESOURCE_COORDINATE* pTileRegionStartCoordinate,
        const D3D11_TILE_REGION_SIZE*          pTileRegionSize,
        ID3D11Buffer*                          pBuffer,
        UINT64                                 BufferStartOffsetInBytes,
        UINT                                   Flags) override;
    void STDMETHODCALLTYPE UpdateTiles(
        ID3D11Resource*                        pDestTiledResource,
        const D3D11_TILED_RESOURCE_COORDINATE* pDestTileRegionStartCoordinate,
        const D3D11_TILE_REGION_SIZE*          pDestTileRegionSize,
        const void*                            pSourceTileData,
        UINT                                   Flags) override;
    HRESULT STDMETHODCALLTYPE ResizeTilePool(ID3D11Buffer* pTilePool, UINT64 NewSizeInBytes) override {
        return real2_ ? real2_->ResizeTilePool(pTilePool, NewSizeInBytes) : E_NOINTERFACE;
    }
    void STDMETHODCALLTYPE TiledResourceBarrier(
        ID3D11DeviceChild* pTiledResourceOrViewAccessBeforeBarrier,
        ID3D11DeviceChild* pTiledResourceOrViewAccessAfterBarrier) override;
    BOOL STDMETHODCALLTYPE IsAnnotationEnabled() override {
        return real2_ ? real2_->IsAnnotationEnabled() : FALSE;
    }
    void STDMETHODCALLTYPE SetMarkerInt(LPCWSTR pLabel, INT Data) override {
        if (real2_) real2_->SetMarkerInt(pLabel, Data);
    }
    void STDMETHODCALLTYPE BeginEventInt(LPCWSTR pLabel, INT Data) override {
        if (real2_) real2_->BeginEventInt(pLabel, Data);
    }
    void STDMETHODCALLTYPE EndEvent() override {
        if (real2_) real2_->EndEvent();
    }

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11DeviceContext3
    // ═══════════════════════════════════════════════════════════════
    void STDMETHODCALLTYPE Flush1(D3D11_CONTEXT_TYPE ContextType, HANDLE hEvent) override {
        if (real3_) real3_->Flush1(ContextType, hEvent);
    }
    void STDMETHODCALLTYPE SetHardwareProtectionState(BOOL HwProtectionEnable) override {
        if (real3_) real3_->SetHardwareProtectionState(HwProtectionEnable);
    }
    void STDMETHODCALLTYPE GetHardwareProtectionState(BOOL* pHwProtectionEnable) override {
        if (real3_) real3_->GetHardwareProtectionState(pHwProtectionEnable);
        else if (pHwProtectionEnable) *pHwProtectionEnable = FALSE;
    }

    // ═══════════════════════════════════════════════════════════════
    //  ID3D11DeviceContext4
    // ═══════════════════════════════════════════════════════════════
    HRESULT STDMETHODCALLTYPE Signal(ID3D11Fence* pFence, UINT64 Value) override {
        return real4_ ? real4_->Signal(pFence, Value) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Wait(ID3D11Fence* pFence, UINT64 Value) override {
        return real4_ ? real4_->Wait(pFence, Value) : E_NOINTERFACE;
    }

    // ═══════════════════════════════════════════════════════════════
    //  Utility: shared SetShaderResources implementation
    // ═══════════════════════════════════════════════════════════════
private:
    // Templated hot-path shared by all six *SetShaderResources methods.
    // `RealSetFn` is a pointer-to-member for the real context's method.
    using SetSRVFn = void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(
        UINT, UINT, ID3D11ShaderResourceView* const*);

    void SetShaderResourcesImpl(
        SetSRVFn real_fn, UINT StartSlot, UINT NumViews,
        ID3D11ShaderResourceView* const* ppSRVs);
    void UpdateSubresourceImpl(
        ID3D11Resource* dst, UINT sub, const D3D11_BOX* box,
        const void* data, UINT row, UINT depth);
    void CopySubresourceRegionImpl(
        ID3D11Resource* dst, UINT dsub, UINT dx, UINT dy, UINT dz,
        ID3D11Resource* src, UINT ssub, const D3D11_BOX* box);

    ID3D11DeviceContext*  real_;
    ID3D11DeviceContext1* real1_        = nullptr;
    ID3D11DeviceContext2* real2_        = nullptr;
    ID3D11DeviceContext3* real3_        = nullptr;
    ID3D11DeviceContext4* real4_        = nullptr;
    VSTCCore*             core_;
    bool                  is_immediate_ = true;
    std::atomic<ULONG>    ref_count_{1};
};

} // namespace vstc
