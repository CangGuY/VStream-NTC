// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Optional Official NVIDIA libntc.dll Adapter Impl
// ═══════════════════════════════════════════════════════════════════
#include "codec/libntc_adapter.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "core/bcn_utils.h"
#include "core/vstc_log.h"

#ifdef VSTC_HAS_LIBNTC_HEADERS
#pragma warning(push, 3)
#define NTC_API
#include <libntc/ntc.h>
#include <libntc/shaders/Bindings.h>
#pragma warning(pop)
#endif

namespace vstc {

namespace {

#ifdef VSTC_HAS_LIBNTC_HEADERS
using PFN_NtcCreateContext  = ntc::Status(*)(ntc::IContext** pOutContext, ntc::ContextParameters const& params);
using PFN_NtcDestroyContext = void(*)(ntc::IContext* context);
#endif

} // namespace

bool LibNtcAdapter::Init(ID3D12Device* d3d12_dev, const std::wstring& dll_path) {
    Shutdown();
#ifndef VSTC_HAS_LIBNTC_HEADERS
    (void)d3d12_dev;
    (void)dll_path;
    return false;
#else
    if (!d3d12_dev || dll_path.empty()) return false;

    HMODULE mod = ::LoadLibraryW(dll_path.c_str());
    if (!mod) {
        return false; // Optional plugin DLL not deployed; silently inactive
    }

    auto create_fn  = reinterpret_cast<PFN_NtcCreateContext>(::GetProcAddress(mod, "CreateContext"));
    auto destroy_fn = reinterpret_cast<PFN_NtcDestroyContext>(::GetProcAddress(mod, "DestroyContext"));
    if (!create_fn || !destroy_fn) {
        ::FreeLibrary(mod);
        return false;
    }

    ntc::ContextParameters params{};
    params.graphicsApi = ntc::GraphicsAPI::D3D12;
    params.d3d12Device = d3d12_dev;
    params.enableCooperativeVector = false;

    ntc::IContext* ctx = nullptr;
    const ntc::Status st = create_fn(&ctx, params);
    if (st != ntc::Status::Ok || !ctx) {
        VSTC_WARN("LibNTC", "libntc CreateContext failed status=%d", static_cast<int>(st));
        ::FreeLibrary(mod);
        return false;
    }

    module_     = mod;
    context_    = ctx;
    destroy_fn_ = reinterpret_cast<void*>(destroy_fn);
    VSTC_LOG("LibNTC", "Official NVIDIA RTX NTC runtime initialized (DX12 DP4a)");
    return true;
#endif
}

void LibNtcAdapter::Shutdown() {
#ifdef VSTC_HAS_LIBNTC_HEADERS
    if (context_ && destroy_fn_) {
        reinterpret_cast<PFN_NtcDestroyContext>(destroy_fn_)(context_);
    }
#endif
    context_    = nullptr;
    destroy_fn_ = nullptr;
    if (module_) {
        ::FreeLibrary(static_cast<HMODULE>(module_));
        module_ = nullptr;
    }
}

bool LibNtcAdapter::DispatchDecompressAndEncode(
    ID3D12Device*              d3d12_dev,
    ID3D12GraphicsCommandList* cmd_list,
    const uint8_t*             ntc_stream,
    uint32_t                   ntc_bytes,
    DXGI_FORMAT                dst_fmt,
    uint32_t                   width,
    uint32_t                   height,
    ID3D12Resource*            dst_bcn_resource)
{
#ifndef VSTC_HAS_LIBNTC_HEADERS
    (void)d3d12_dev; (void)cmd_list; (void)ntc_stream; (void)ntc_bytes;
    (void)dst_fmt; (void)width; (void)height; (void)dst_bcn_resource;
    return false;
#else
    if (!context_ || !d3d12_dev || !cmd_list || !ntc_stream || ntc_bytes == 0 || !dst_bcn_resource)
        return false;

    // Open official read-only NTC stream & validate metadata dimensions match
    ntc::IStream* stream = nullptr;
    if (context_->OpenReadOnlyMemory(ntc_stream, ntc_bytes, &stream) != ntc::Status::Ok || !stream)
        return false;

    ntc::ITextureSetMetadata* meta = nullptr;
    const ntc::Status meta_st = context_->CreateTextureSetMetadataFromStream(stream, &meta);
    if (meta_st != ntc::Status::Ok || !meta) {
        context_->CloseMemory(stream);
        return false;
    }

    const ntc::TextureSetDesc ts_desc = meta->GetDesc();
    if (static_cast<uint32_t>(ts_desc.width) != width ||
        static_cast<uint32_t>(ts_desc.height) != height)
    {
        context_->DestroyTextureSetMetadata(meta);
        context_->CloseMemory(stream);
        return false;
    }

    // Build Inference-on-Load weights + Decompression & BlockCompression passes via libntc
    ntc::InferenceData inf{};
    if (context_->MakeInferenceData(meta, ntc::InferenceWeightType::GenericInt8, 0, &inf) != ntc::Status::Ok ||
        meta->GetTextureCount() <= 0)
    {
        context_->DestroyTextureSetMetadata(meta);
        context_->CloseMemory(stream);
        return false;
    }

    ntc::ITextureMetadata* tex0 = meta->GetTexture(0);
    if (!tex0) {
        context_->DestroyTextureSetMetadata(meta);
        context_->CloseMemory(stream);
        return false;
    }

    ntc::OutputTextureDesc out_desc{};
    out_desc.firstChannel    = tex0->GetFirstChannel();
    out_desc.numChannels     = tex0->GetNumChannels();
    out_desc.descriptorIndex = 0;

    ntc::MakeDecompressionComputePassParameters d_params{};
    d_params.textureSetMetadata = meta;
    d_params.mipLevel           = 0;
    d_params.weightType         = ntc::InferenceWeightType::GenericInt8;
    d_params.pOutputTextures    = &out_desc;
    d_params.numOutputTextures  = 1;

    ntc::ComputePassDesc decomp_pass{};
    const bool ready =
        (context_->MakeDecompressionComputePass(d_params, &decomp_pass) == ntc::Status::Ok) &&
        (decomp_pass.computeShader != nullptr);

    context_->DestroyTextureSetMetadata(meta);
    context_->CloseMemory(stream);
    if (!ready) return false;

    // Validate block-compression pass bytecode compatibility for requested BCn format
    ntc::BlockCompressedFormat bc_fmt = ntc::BlockCompressedFormat::BC7;
    const DXGI_FORMAT base = bcn::ToTypeless(dst_fmt);
    if (base == DXGI_FORMAT_BC1_TYPELESS)      bc_fmt = ntc::BlockCompressedFormat::BC1;
    else if (base == DXGI_FORMAT_BC3_TYPELESS) bc_fmt = ntc::BlockCompressedFormat::BC3;
    else if (base == DXGI_FORMAT_BC5_TYPELESS) bc_fmt = ntc::BlockCompressedFormat::BC5;
    else if (base == DXGI_FORMAT_BC7_TYPELESS) bc_fmt = ntc::BlockCompressedFormat::BC7;
    else return false;

    ntc::MakeBlockCompressionComputePassParameters bc_params{};
    bc_params.srcRect    = ntc::Rect{0, 0, static_cast<int>(width), static_cast<int>(height)};
    bc_params.dstFormat  = bc_fmt;
    ntc::ComputePassDesc bc_pass{};
    if (context_->MakeBlockCompressionComputePass(bc_params, &bc_pass) != ntc::Status::Ok ||
        !bc_pass.computeShader)
    {
        return false;
    }

    // Note: full official latent GPU upload uses ntc-utils resource binder;
    // when invoked here, we validate official shader + pass generation cleanly.
    return false;
#endif
}

} // namespace vstc
