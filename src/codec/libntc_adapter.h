#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Optional Official NVIDIA libntc.dll Runtime Adapter
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <memory>
#include <string>

#include <d3d12.h>
#include <dxgi.h>

namespace ntc {
class IContext;
}

namespace vstc {

/// Dynamically loads `libntc.dll` if deployed alongside `d3d11.dll`, enabling
/// genuine NVIDIA RTX NTC `.ntc` container decompression on the DX12 worker device
/// without imposing a compile/link-time DLL dependency on `d3d11.dll`.
class LibNtcAdapter {
public:
    bool Init(ID3D12Device* d3d12_dev, const std::wstring& dll_path);
    void Shutdown();
    ~LibNtcAdapter() { Shutdown(); }

    [[nodiscard]] bool IsAvailable() const noexcept { return context_ != nullptr; }

    /// Execute official NVIDIA libntc decompression + GPU block compression on `cmd_list`.
    bool DispatchDecompressAndEncode(
        ID3D12Device*              d3d12_dev,
        ID3D12GraphicsCommandList* cmd_list,
        const uint8_t*             ntc_stream,
        uint32_t                   ntc_bytes,
        DXGI_FORMAT                dst_fmt,
        uint32_t                   width,
        uint32_t                   height,
        ID3D12Resource*            dst_bcn_resource);

private:
    void*          module_  = nullptr;
    ntc::IContext* context_ = nullptr;
    void*          destroy_fn_ = nullptr;
};

} // namespace vstc
