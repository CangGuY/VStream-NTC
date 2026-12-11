#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Pluggable Cold Texture Codec Backend Interface
// ═══════════════════════════════════════════════════════════════════
#include <cstdint>
#include <string>
#include <vector>

#include <d3d11.h>
#include <dxgi.h>

#include "pak/ntcpak_format.h"

namespace vstc {

struct ColdDecodeRequest {
    uint64_t            fingerprint         = 0;
    DXGI_FORMAT         format              = DXGI_FORMAT_UNKNOWN;
    uint32_t            width               = 0;
    uint32_t            height              = 0;
    uint16_t            mip_levels          = 1;
    ColdCodecId         codec_id            = ColdCodecId::None;
    const uint8_t*      payload             = nullptr;
    uint32_t            payload_size        = 0;
    uint32_t            unpacked_mip0_bytes = 0;

    // Channel A target (non-null when SHARED_NTHANDLE zero-copy is enabled for this texture).
    ID3D11Texture2D*    shared_dst_tex      = nullptr;
    HANDLE              shared_tex_handle   = nullptr;
};

struct ColdDecodeResult {
    bool     success          = false;
    bool     used_channel_a   = false;   // True if DX12 wrote directly into shared_dst_tex subresource 0
    uint64_t fence_value      = 0;       // Shared fence value to Wait() on DX11 ImmediateContext
    float    gpu_elapsed_ms   = 0.0f;    // Total GPU Compute duration measured via timestamp query
    float    max_submit_ms    = 0.0f;    // Longest single GPU CommandList submit duration
    uint32_t bytes_written    = 0;       // Mip 0 BCn bytes written into host_dst or shared tex
};

/// Unified offline encode / runtime async decode backend abstraction.
class IColdCodecBackend {
public:
    virtual ~IColdCodecBackend() = default;

    [[nodiscard]] virtual ColdCodecId CodecId() const noexcept = 0;
    [[nodiscard]] virtual const char* Name() const noexcept = 0;

    /// Offline encode raw Mip 0 BCn blocks into cold compressed archive payload.
    virtual bool EncodeOffline(
        DXGI_FORMAT           fmt,
        uint32_t              width,
        uint32_t              height,
        const uint8_t*        mip0_bcn,
        uint32_t              mip0_bytes,
        std::vector<uint8_t>& out_payload) = 0;

    /// Runtime decode (to Channel A shared DX11 texture or Channel B `host_dst` Pinned RAM).
    virtual ColdDecodeResult DecodeToBCn(
        const ColdDecodeRequest& req,
        uint8_t*                 host_dst,
        uint32_t                 host_dst_capacity) = 0;
};

} // namespace vstc
