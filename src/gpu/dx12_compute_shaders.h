#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  HLSL CS 5.0 Shaders for DX12 Worker Backend
// ═══════════════════════════════════════════════════════════════════

namespace vstc::shaders {

inline constexpr const char* kDecompressNeuralLatentHLSL = R"HLSL(
cbuffer DecompressCB : register(b0) {
    uint StripY;
    uint StripH;
    uint TotalW;
    uint TotalH;
};

ByteAddressBuffer LatentBlob : register(t0);
RWByteAddressBuffer DecodedRgba : register(u0);

int SignExtendInt8(uint packed, uint lane) {
    int v = int((packed >> (lane * 8u)) & 0xFFu);
    return (v >= 128) ? (v - 256) : v;
}

uint UnpackUint8(uint packed, uint lane) {
    return (packed >> (lane * 8u)) & 0xFFu;
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= TotalW || dtid.y >= StripH) return;

    uint gx = dtid.x;
    uint gy = StripY + dtid.y;
    if (gy >= TotalH) return;

    uint4 hdr1 = LatentBlob.Load4(12); // [12]=tile_cols, [16]=tile_rows, [20]=latent_w, [24]=latent_h
    uint tile_cols = hdr1.x;
    uint tile_rows = hdr1.y;
    uint latent_w  = hdr1.z;
    uint latent_h  = hdr1.w;

    uint4 offs = LatentBlob.Load4(28); // tile_off, latent_off, gain_off, residual_off
    uint tile_off     = offs.x;
    uint latent_off   = offs.y;
    uint gain_off     = offs.z;
    uint residual_off = offs.w;

    uint tx = min(gx >> 4, tile_cols - 1u);
    uint ty = min(gy >> 4, tile_rows - 1u);
    uint4 meta = LatentBlob.Load4(tile_off + (ty * tile_cols + tx) * 16u);

    int px_q2 = int(gx) * 64 + 32 - 128;
    int py_q2 = int(gy) * 64 + 32 - 128;
    int x0 = clamp(px_q2 >= 0 ? (px_q2 >> 8) : 0, 0, int(latent_w) - 1);
    int y0 = clamp(py_q2 >= 0 ? (py_q2 >> 8) : 0, 0, int(latent_h) - 1);
    int x1 = min(x0 + 1, int(latent_w) - 1);
    int y1 = min(y0 + 1, int(latent_h) - 1);
    int wx = clamp(px_q2 - (x0 << 8), 0, 256);
    int wy = clamp(py_q2 - (y0 << 8), 0, 256);

    uint p00 = LatentBlob.Load(latent_off + (uint(y0) * latent_w + uint(x0)) * 4u);
    uint p10 = LatentBlob.Load(latent_off + (uint(y0) * latent_w + uint(x1)) * 4u);
    uint p01 = LatentBlob.Load(latent_off + (uint(y1) * latent_w + uint(x0)) * 4u);
    uint p11 = LatentBlob.Load(latent_off + (uint(y1) * latent_w + uint(x1)) * 4u);

    int z[4];
    [unroll]
    for (uint c = 0u; c < 4u; ++c) {
        int v00 = SignExtendInt8(p00, c);
        int v10 = SignExtendInt8(p10, c);
        int v01 = SignExtendInt8(p01, c);
        int v11 = SignExtendInt8(p11, c);
        int top = v00 * (256 - wx) + v10 * wx;
        int bot = v01 * (256 - wx) + v11 * wx;
        z[c] = (top * (256 - wy) + bot * wy) >> 16;
    }

    int h[8];
    [unroll]
    for (uint hi = 0u; hi < 8u; ++hi) {
        uint w1p = LatentBlob.Load(48u + hi * 4u);
        int b1v  = int(LatentBlob.Load(80u + hi * 4u));
        int acc = b1v
            + SignExtendInt8(w1p, 0u) * z[0]
            + SignExtendInt8(w1p, 1u) * z[1]
            + SignExtendInt8(w1p, 2u) * z[2]
            + SignExtendInt8(w1p, 3u) * z[3];
        h[hi] = max(0, acc >> 6);
    }

    int r_q6[4];
    [unroll]
    for (uint co = 0u; co < 4u; ++co) {
        uint w2lo = LatentBlob.Load(112u + (co * 2u + 0u) * 4u);
        uint w2hi = LatentBlob.Load(112u + (co * 2u + 1u) * 4u);
        int  b2v  = int(LatentBlob.Load(144u + co * 4u));
        int acc = b2v
            + SignExtendInt8(w2lo, 0u) * h[0] + SignExtendInt8(w2lo, 1u) * h[1]
            + SignExtendInt8(w2lo, 2u) * h[2] + SignExtendInt8(w2lo, 3u) * h[3]
            + SignExtendInt8(w2hi, 0u) * h[4] + SignExtendInt8(w2hi, 1u) * h[5]
            + SignExtendInt8(w2hi, 2u) * h[6] + SignExtendInt8(w2hi, 3u) * h[7];
        r_q6[co] = acc >> 6;
    }

    uint lx = min(gx >> 2, latent_w - 1u);
    uint ly = min(gy >> 2, latent_h - 1u);
    uint b_idx = ly * latent_w + lx;
    uint gain_word = LatentBlob.Load(gain_off + (b_idx >> 2) * 4u);
    int gain_step = int((gain_word >> ((b_idx & 3u) * 8u)) & 0xFFu);

    uint lin = gy * TotalW + gx;
    uint res_word = LatentBlob.Load(residual_off + (lin >> 4) * 4u);
    uint q2 = (res_word >> ((lin & 15u) * 2u)) & 3u;
    int res_mul = (q2 == 0u) ? -3 : ((q2 == 1u) ? -1 : ((q2 == 2u) ? 1 : 3));

    uint out_px = 0u;
    [unroll]
    for (uint ch = 0u; ch < 4u; ++ch) {
        int mean_c = int(UnpackUint8(meta.x, ch));
        int half_c = int(UnpackUint8(meta.y, ch));
        int axis_c = SignExtendInt8(meta.z, ch);
        int base_v = mean_c + ((r_q6[ch] * half_c) >> 6);
        int delta  = (axis_c * gain_step * res_mul) >> 8;
        uint val   = uint(clamp(base_v + delta, 0, 255));
        out_px |= (val << (ch * 8u));
    }

    uint dst_off = (dtid.y * TotalW + gx) * 4u;
    DecodedRgba.Store(dst_off, out_px);
}
)HLSL";

inline constexpr const char* kEncodeBCnHLSL = R"HLSL(
cbuffer EncodeCB : register(b0) {
    uint TotalW;
    uint StripH;
    uint BlocksX;
    uint BlocksY;
    uint DstRowPitch;
    uint FormatKind;   // 1=BC1, 2=BC2, 3=BC3, 4=BC4, 5=BC5, 7=BC7
    uint IsSnorm;      // 1 for BC4_SNORM / BC5_SNORM (stored biased +128 in RGBA8)
    uint Pad0;
};

ByteAddressBuffer DecodedRgba : register(t0);
RWByteAddressBuffer EncodedBcn : register(u0);

uint4 UnpackPx(uint packed) {
    return uint4(
        packed & 0xFFu,
        (packed >> 8u) & 0xFFu,
        (packed >> 16u) & 0xFFu,
        (packed >> 24u) & 0xFFu);
}

uint Pack565(uint3 rgb) {
    return ((rgb.x >> 3u) << 11u) | ((rgb.y >> 2u) << 5u) | (rgb.z >> 3u);
}

uint3 Expand565(uint c) {
    uint r = (c >> 11u) & 31u;
    uint g = (c >> 5u) & 63u;
    uint b = c & 31u;
    return uint3((r << 3u) | (r >> 2u), (g << 2u) | (g >> 4u), (b << 3u) | (b >> 2u));
}

uint2 EncodeBC1Core(uint4 px[16]) {
    uint3 mn = uint3(255u, 255u, 255u);
    uint3 mx = uint3(0u, 0u, 0u);
    [unroll]
    for (int i0 = 0; i0 < 16; ++i0) {
        mn = min(mn, px[i0].xyz);
        mx = max(mx, px[i0].xyz);
    }

    uint c0 = Pack565(mx);
    uint c1 = Pack565(mn);
    if (c0 < c1) { uint t = c0; c0 = c1; c1 = t; }

    uint idx = 0u;
    if (c0 != c1) {
        int3 p0 = int3(Expand565(c0));
        int3 p1 = int3(Expand565(c1));
        int3 p2 = (2 * p0 + p1 + 1) / 3;
        int3 p3 = (p0 + 2 * p1 + 1) / 3;
        [unroll]
        for (int i1 = 0; i1 < 16; ++i1) {
            int3 q = int3(px[i1].xyz);
            int3 d0 = q - p0; uint e0 = uint(dot(d0, d0));
            int3 d1 = q - p1; uint e1 = uint(dot(d1, d1));
            int3 d2 = q - p2; uint e2 = uint(dot(d2, d2));
            int3 d3 = q - p3; uint e3 = uint(dot(d3, d3));
            uint best = 0u; uint be = e0;
            if (e1 < be) { be = e1; best = 1u; }
            if (e2 < be) { be = e2; best = 2u; }
            if (e3 < be) { best = 3u; }
            idx |= (best << (uint(i1) * 2u));
        }
    }
    return uint2(c0 | (c1 << 16u), idx);
}

uint2 EncodeBC4Channel(int vals[16], bool is_signed) {
    int mn = 255;
    int mx = -255;
    [unroll]
    for (int i0 = 0; i0 < 16; ++i0) {
        int v = is_signed ? clamp(vals[i0] - 128, -127, 127) : vals[i0];
        mn = min(mn, v);
        mx = max(mx, v);
    }
    uint b0 = uint(mx) & 0xFFu;
    uint b1 = uint(mn) & 0xFFu;
    uint lo = b0 | (b1 << 8u);
    uint hi = 0u;

    if (mx != mn) {
        int pal[8];
        pal[0] = mx; pal[1] = mn;
        [unroll]
        for (int k0 = 1; k0 <= 6; ++k0) pal[k0 + 1] = ((7 - k0) * mx + k0 * mn) / 7;

        [unroll]
        for (int i1 = 0; i1 < 16; ++i1) {
            int v = is_signed ? clamp(vals[i1] - 128, -127, 127) : vals[i1];
            uint best = 0u;
            int be = 1000000;
            [unroll]
            for (int k1 = 0; k1 < 8; ++k1) {
                int d = abs(v - pal[k1]);
                if (d < be) { be = d; best = uint(k1); }
            }
            uint bitpos = 16u + uint(i1) * 3u;
            if (bitpos + 3u <= 32u) {
                lo |= (best << bitpos);
            } else if (bitpos < 32u) {
                lo |= (best << bitpos);
                hi |= (best >> (32u - bitpos));
            } else {
                hi |= (best << (bitpos - 32u));
            }
        }
    }
    return uint2(lo, hi);
}

uint4 EncodeBC7Mode6(uint4 px[16]) {
    static const uint kWeights4[16] = {0u,4u,9u,13u,17u,21u,26u,30u,34u,38u,43u,47u,51u,55u,60u,64u};

    uint4 mn = uint4(255u, 255u, 255u, 255u);
    uint4 mx = uint4(0u, 0u, 0u, 0u);
    [unroll]
    for (int i0 = 0; i0 < 16; ++i0) {
        mn = min(mn, px[i0]);
        mx = max(mx, px[i0]);
    }

    uint4 ep0 = mn >> 1u;
    uint4 ep1 = mx >> 1u;
    uint p0 = mn.x & 1u;
    uint p1 = mx.x & 1u;

    int4 q0 = int4((ep0 << 1u) | p0);
    int4 q1 = int4((ep1 << 1u) | p1);

    uint idx[16];
    [unroll]
    for (int i1 = 0; i1 < 16; ++i1) {
        int4 target = int4(px[i1]);
        uint best = 0u;
        uint be = 0xFFFFFFFFu;
        [unroll]
        for (uint k0 = 0u; k0 < 16u; ++k0) {
            int w = int(kWeights4[k0]);
            int4 pred = (q0 * (64 - w) + q1 * w + 32) >> 6;
            int4 d = target - pred;
            uint err = uint(dot(d, d));
            if (err < be) { be = err; best = k0; }
        }
        idx[i1] = best;
    }

    if (idx[0] >= 8u) {
        uint4 tep = ep0; ep0 = ep1; ep1 = tep;
        uint tp = p0; p0 = p1; p1 = tp;
        [unroll]
        for (int i2 = 0; i2 < 16; ++i2) idx[i2] = 15u - idx[i2];
    }

    uint w0 = 0x40u
        | (ep0.x << 7u)
        | (ep1.x << 14u)
        | (ep0.y << 21u)
        | ((ep1.y & 0xFu) << 28u);

    uint w1 = ((ep1.y >> 4u) & 0x7u)
        | (ep0.z << 3u)
        | (ep1.z << 10u)
        | (ep0.w << 17u)
        | (ep1.w << 24u)
        | (p0 << 31u);

    uint w2 = p1
        | ((idx[0] & 7u) << 1u)
        | (idx[1] << 4u) | (idx[2] << 8u) | (idx[3] << 12u)
        | (idx[4] << 16u) | (idx[5] << 20u) | (idx[6] << 24u) | (idx[7] << 28u);

    uint w3 = idx[8] | (idx[9] << 4u) | (idx[10] << 8u) | (idx[11] << 12u)
        | (idx[12] << 16u) | (idx[13] << 20u) | (idx[14] << 24u) | (idx[15] << 28u);

    return uint4(w0, w1, w2, w3);
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    uint bx = dtid.x;
    uint by = dtid.y;
    if (bx >= BlocksX || by >= BlocksY) return;

    uint4 px[16];
    [unroll]
    for (uint py = 0u; py < 4u; ++py) {
        uint y = min(by * 4u + py, StripH - 1u);
        [unroll]
        for (uint pxi = 0u; pxi < 4u; ++pxi) {
            uint x = min(bx * 4u + pxi, TotalW - 1u);
            uint packed = DecodedRgba.Load((y * TotalW + x) * 4u);
            px[py * 4u + pxi] = UnpackPx(packed);
        }
    }

    if (FormatKind == 1u) {
        uint2 bc1 = EncodeBC1Core(px);
        EncodedBcn.Store2(by * DstRowPitch + bx * 8u, bc1);
    } else if (FormatKind == 2u) {
        uint alo = 0u;
        uint ahi = 0u;
        [unroll]
        for (uint ia2 = 0u; ia2 < 8u; ++ia2) {
            uint a0 = (px[ia2].w * 15u + 127u) / 255u;
            uint a1 = (px[ia2 + 8u].w * 15u + 127u) / 255u;
            alo |= (a0 << (ia2 * 4u));
            ahi |= (a1 << (ia2 * 4u));
        }
        uint2 rgb2 = EncodeBC1Core(px);
        EncodedBcn.Store4(by * DstRowPitch + bx * 16u, uint4(alo, ahi, rgb2.x, rgb2.y));
    } else if (FormatKind == 3u) {
        int a[16];
        [unroll] for (int ia = 0; ia < 16; ++ia) a[ia] = int(px[ia].w);
        uint2 alpha = EncodeBC4Channel(a, false);
        uint2 rgb   = EncodeBC1Core(px);
        EncodedBcn.Store4(by * DstRowPitch + bx * 16u, uint4(alpha.x, alpha.y, rgb.x, rgb.y));
    } else if (FormatKind == 4u) {
        int r0[16];
        [unroll] for (int ic = 0; ic < 16; ++ic) r0[ic] = int(px[ic].x);
        uint2 bc4 = EncodeBC4Channel(r0, IsSnorm != 0u);
        EncodedBcn.Store2(by * DstRowPitch + bx * 8u, bc4);
    } else if (FormatKind == 5u) {
        int c0[16]; int c1[16];
        [unroll] for (int ib = 0; ib < 16; ++ib) { c0[ib] = int(px[ib].x); c1[ib] = int(px[ib].y); }
        uint2 b0 = EncodeBC4Channel(c0, IsSnorm != 0u);
        uint2 b1 = EncodeBC4Channel(c1, IsSnorm != 0u);
        EncodedBcn.Store4(by * DstRowPitch + bx * 16u, uint4(b0.x, b0.y, b1.x, b1.y));
    } else {
        uint4 bc7 = EncodeBC7Mode6(px);
        EncodedBcn.Store4(by * DstRowPitch + bx * 16u, bc7);
    }
}
)HLSL";

inline constexpr const char* kDecodeAndDownsampleBCnHLSL = R"HLSL(
cbuffer DownsampleCB : register(b0) {
    uint LowW;
    uint StripOutH;
    uint SrcBlocksX;
    uint SrcCompactPitch;
    uint FormatKind; // 1=BC1, 2=BC2, 3=BC3, 4=BC4, 5=BC5, 7=BC7
    uint IsSnorm;    // 1 for BC4_SNORM / BC5_SNORM (bias +128 in RGBA8)
    uint DivShift;   // 1 = 2x2 box, 2 = 4x4 box
    uint Pad0;
};

ByteAddressBuffer SrcBcnStrip : register(t0);
RWByteAddressBuffer DecodedRgba : register(u0);

static const uint kPart2[64] = {
    0xccccu,0x8888u,0xeeeeu,0xecc8u,0xc880u,0xfeecu,0xfec8u,0xec80u,
    0xc800u,0xffecu,0xfe80u,0xe800u,0xffe8u,0xff00u,0xfff0u,0xf000u,
    0xf710u,0x008eu,0x7100u,0x08ceu,0x008cu,0x7310u,0x3100u,0x8cceu,
    0x088cu,0x3110u,0x6666u,0x366cu,0x17e8u,0x0ff0u,0x718eu,0x399cu,
    0xaaaau,0xf0f0u,0x5a5au,0x33ccu,0x3c3cu,0x55aau,0x9696u,0xa55au,
    0x73ceu,0x13c8u,0x324cu,0x3bdcu,0x6996u,0xc33cu,0x9966u,0x0660u,
    0x0272u,0x04e4u,0x4e40u,0x2720u,0xc936u,0x936cu,0x39c6u,0x639cu,
    0x9336u,0x9cc6u,0x817eu,0xe718u,0xccf0u,0x0fccu,0x7744u,0xee22u
};

static const uint kPart3[64] = {
    0xaa685050u,0x6a5a5040u,0x5a5a4200u,0x5450a0a8u,0xa5a50000u,0xa0a05050u,0x5555a0a0u,0x5a5a5050u,
    0xaa550000u,0xaa555500u,0xaaaa5500u,0x90909090u,0x94949494u,0xa4a4a4a4u,0xa9a59450u,0x2a0a4250u,
    0xa5945040u,0x0a425054u,0xa5a5a500u,0x55a0a0a0u,0xa8a85454u,0x6a6a4040u,0xa4a45000u,0x1a1a0500u,
    0x0050a4a4u,0xaaa59090u,0x14696914u,0x69691400u,0xa08585a0u,0xaa821414u,0x50a4a450u,0x6a5a0200u,
    0xa9a58000u,0x5090a0a8u,0xa8a09050u,0x24242424u,0x00aa5500u,0x24924924u,0x24499224u,0x50a50a50u,
    0x500aa550u,0xaaaa4444u,0x66660000u,0xa5a0a5a0u,0x50a050a0u,0x69286928u,0x44aaaa44u,0x66666600u,
    0xaa444444u,0x54a854a8u,0x95809580u,0x96969600u,0xa85454a8u,0x80959580u,0xaa141414u,0x96960000u,
    0xaaaa1414u,0xa05050a0u,0xa0a5a5a0u,0x96000000u,0x40804080u,0xa9a8a9a8u,0xaaaaaa44u,0x2a4a5254u
};

static const uint kAnc[64] = {
    0xf3fu,0x83fu,0x8ffu,0x3ffu,0xf8fu,0xf3fu,0x3ffu,0x8ffu,
    0xf8fu,0xf8fu,0xf6fu,0xf6fu,0xf6fu,0xf5fu,0xf3fu,0x83fu,
    0xf3fu,0x832u,0xf88u,0x3f2u,0xf32u,0x838u,0xf68u,0x8afu,
    0x352u,0xf88u,0x682u,0xa62u,0xf88u,0xf58u,0xaf2u,0x8f2u,
    0xf8fu,0x3ffu,0xf36u,0xa58u,0xa62u,0x8a8u,0x98fu,0xaffu,
    0x6f2u,0xf38u,0x8f2u,0xf52u,0x3f2u,0x6ffu,0x6ffu,0x8f6u,
    0xf36u,0x3f2u,0xf56u,0xf58u,0xf5fu,0xf8fu,0xf52u,0xfa2u,
    0xf5fu,0xfafu,0xf8fu,0xfdfu,0x3ffu,0xfc2u,0xf32u,0x83fu
};

uint3 Expand565Dec(uint c) {
    uint r = (c >> 11u) & 31u;
    uint g = (c >> 5u) & 63u;
    uint b = c & 31u;
    return uint3((r << 3u) | (r >> 2u), (g << 2u) | (g >> 4u), (b << 3u) | (b >> 2u));
}

uint4 DecodeBC1Px(uint2 b, uint pidx, bool punchthrough) {
    uint c0 = b.x & 0xFFFFu;
    uint c1 = b.x >> 16u;
    int3 p0 = int3(Expand565Dec(c0));
    int3 p1 = int3(Expand565Dec(c1));
    uint code = (b.y >> (pidx * 2u)) & 3u;
    if (!punchthrough || c0 > c1) {
        if (code == 0u) return uint4(p0, 255u);
        if (code == 1u) return uint4(p1, 255u);
        if (code == 2u) return uint4((2 * p0 + p1 + 1) / 3, 255u);
        return uint4((p0 + 2 * p1 + 1) / 3, 255u);
    } else {
        if (code == 0u) return uint4(p0, 255u);
        if (code == 1u) return uint4(p1, 255u);
        if (code == 2u) return uint4((p0 + p1) / 2, 255u);
        return uint4(0u, 0u, 0u, 0u);
    }
}

uint DecodeBC4Val(uint2 b, uint pidx, bool is_snorm) {
    uint b0u = b.x & 0xFFu;
    uint b1u = (b.x >> 8u) & 0xFFu;
    int e0 = int(b0u);
    int e1 = int(b1u);
    int min_v = 0;
    int max_v = 255;
    if (is_snorm) {
        e0 = (b0u >= 128u) ? (int(b0u) - 256) : int(b0u);
        e1 = (b1u >= 128u) ? (int(b1u) - 256) : int(b1u);
        e0 = max(e0, -127);
        e1 = max(e1, -127);
        min_v = -127;
        max_v = 127;
    }

    uint bitpos = 16u + pidx * 3u;
    uint code = 0u;
    if (bitpos + 3u <= 32u) {
        code = (b.x >> bitpos) & 7u;
    } else if (bitpos < 32u) {
        code = ((b.x >> bitpos) | (b.y << (32u - bitpos))) & 7u;
    } else {
        code = (b.y >> (bitpos - 32u)) & 7u;
    }

    int val = e0;
    if (code == 1u) {
        val = e1;
    } else if (code > 1u) {
        if (e0 > e1) {
            int num = (8 - int(code)) * e0 + (int(code) - 1) * e1;
            val = int(round(float(num) / 7.0f));
        } else {
            if (code == 6u) val = min_v;
            else if (code == 7u) val = max_v;
            else {
                int num = (6 - int(code)) * e0 + (int(code) - 1) * e1;
                val = int(round(float(num) / 5.0f));
            }
        }
    }
    if (is_snorm) {
        return uint(clamp(val + 128, 1, 255));
    }
    return uint(clamp(val, 0, 255));
}

uint ReadBits(uint4 blk, inout uint bit_pos, uint count) {
    if (count == 0u) return 0u;
    uint w = bit_pos >> 5u;
    uint b = bit_pos & 31u;
    uint word0 = (w == 0u) ? blk.x : ((w == 1u) ? blk.y : ((w == 2u) ? blk.z : blk.w));
    uint v = word0 >> b;
    if (b + count > 32u) {
        uint w1 = w + 1u;
        uint word1 = (w1 == 1u) ? blk.y : ((w1 == 2u) ? blk.z : ((w1 == 3u) ? blk.w : 0u));
        v |= (word1 << (32u - b));
    }
    bit_pos += count;
    return v & ((1u << count) - 1u);
}

uint ReadBitsAt(uint4 blk, uint bit_pos, uint count) {
    uint p = bit_pos;
    return ReadBits(blk, p, count);
}

uint UnquantizeBC7(uint v, uint prec) {
    if (prec >= 8u) return v & 0xFFu;
    return ((v << (8u - prec)) | (v >> (2u * prec - 8u))) & 0xFFu;
}

uint BC7Weight(uint bits, uint idx) {
    static const uint kW2[4]  = {0u, 21u, 43u, 64u};
    static const uint kW3[8]  = {0u, 9u, 18u, 27u, 37u, 46u, 55u, 64u};
    static const uint kW4[16] = {0u, 4u, 9u, 13u, 17u, 21u, 26u, 30u, 34u, 38u, 43u, 47u, 51u, 55u, 60u, 64u};
    if (bits == 2u) return kW2[idx & 3u];
    else if (bits == 3u) return kW3[idx & 7u];
    else return kW4[idx & 15u];
}

void DecodeBC7BlockSample(uint4 blk, uint lx0, uint ly0, uint win_dim, out uint4 sum_rgba) {
    sum_rgba = uint4(0u, 0u, 0u, 0u);
    if ((blk.x & 0x7Fu) == 0x40u) {
        // Fast exact Mode 6 path (register-only, avoids FXC indexableTemp array bugs)
        uint r0 = (blk.x >> 7u) & 0x7Fu;
        uint r1 = (blk.x >> 14u) & 0x7Fu;
        uint g0 = (blk.x >> 21u) & 0x7Fu;
        uint g1 = ((blk.x >> 28u) & 0xFu) | ((blk.y & 0x7u) << 4u);
        uint b0 = (blk.y >> 3u) & 0x7Fu;
        uint b1 = (blk.y >> 10u) & 0x7Fu;
        uint a0 = (blk.y >> 17u) & 0x7Fu;
        uint a1 = (blk.y >> 24u) & 0x7Fu;
        uint p0 = (blk.y >> 31u) & 1u;
        uint p1 = blk.z & 1u;

        uint4 e0 = uint4((r0 << 1u) | p0, (g0 << 1u) | p0, (b0 << 1u) | p0, (a0 << 1u) | p0);
        uint4 e1 = uint4((r1 << 1u) | p1, (g1 << 1u) | p1, (b1 << 1u) | p1, (a1 << 1u) | p1);

        static const uint kW4m6[16] = {0u,4u,9u,13u,17u,21u,26u,30u,34u,38u,43u,47u,51u,55u,60u,64u};
        for (uint dy = 0u; dy < win_dim; ++dy) {
            for (uint dx = 0u; dx < win_dim; ++dx) {
                uint pidx = (ly0 + dy) * 4u + (lx0 + dx);
                uint idx = (pidx == 0u) ? ((blk.z >> 1u) & 7u)
                         : ((pidx < 8u) ? ((blk.z >> (pidx * 4u)) & 0xFu)
                                        : ((blk.w >> ((pidx - 8u) * 4u)) & 0xFu));
                uint w = kW4m6[idx];
                sum_rgba += ((64u - w) * e0 + w * e1 + 32u) >> 6u;
            }
        }
        return;
    }

    uint mode = 8u;
    if      ((blk.x & 1u) != 0u)   mode = 0u;
    else if ((blk.x & 2u) != 0u)   mode = 1u;
    else if ((blk.x & 4u) != 0u)   mode = 2u;
    else if ((blk.x & 8u) != 0u)   mode = 3u;
    else if ((blk.x & 16u) != 0u)  mode = 4u;
    else if ((blk.x & 32u) != 0u)  mode = 5u;
    else if ((blk.x & 128u) != 0u) mode = 7u;
    if (mode >= 8u) {
        sum_rgba = uint4(0u, 0u, 0u, 255u * win_dim * win_dim);
        return;
    }

    static const uint kNs[8]  = {3u, 2u, 3u, 2u, 1u, 1u, 1u, 2u};
    static const uint kPb[8]  = {4u, 6u, 6u, 6u, 0u, 0u, 0u, 6u};
    static const uint kCb[8]  = {4u, 6u, 5u, 7u, 5u, 7u, 7u, 5u};
    static const uint kAb[8]  = {0u, 0u, 0u, 0u, 6u, 8u, 7u, 5u};
    static const uint kEpb[8] = {1u, 0u, 0u, 1u, 0u, 0u, 1u, 1u};
    static const uint kSpb[8] = {0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
    static const uint kIb[8]  = {3u, 3u, 2u, 2u, 2u, 2u, 4u, 2u};

    uint ns  = kNs[mode];
    uint pb  = kPb[mode];
    uint cb  = kCb[mode];
    uint ab  = kAb[mode];
    uint epb = kEpb[mode];
    uint spb = kSpb[mode];
    uint ib  = kIb[mode];
    uint has_p = (epb | spb);
    uint c_prec = cb + has_p;
    uint a_prec = (ab > 0u) ? (ab + has_p) : 8u;

    uint pos = mode + 1u;
    uint part = ReadBits(blk, pos, pb);
    uint rot  = (mode == 4u || mode == 5u) ? ReadBits(blk, pos, 2u) : 0u;
    uint isb  = (mode == 4u) ? ReadBits(blk, pos, 1u) : 0u;

    uint4 ep[6];
    [unroll] for (uint kinit = 0u; kinit < 6u; ++kinit) ep[kinit] = uint4(0u, 0u, 0u, 255u);

    uint num_ep = ns * 2u;
    [unroll] for (uint ir = 0u; ir < 6u; ++ir) { if (ir < num_ep) ep[ir].x = ReadBits(blk, pos, cb); }
    [unroll] for (uint ig = 0u; ig < 6u; ++ig) { if (ig < num_ep) ep[ig].y = ReadBits(blk, pos, cb); }
    [unroll] for (uint ibc = 0u; ibc < 6u; ++ibc) { if (ibc < num_ep) ep[ibc].z = ReadBits(blk, pos, cb); }
    if (ab > 0u) {
        [unroll] for (uint ia = 0u; ia < 6u; ++ia) { if (ia < num_ep) ep[ia].w = ReadBits(blk, pos, ab); }
    }

    if (epb != 0u) {
        [unroll] for (uint ip = 0u; ip < 6u; ++ip) {
            if (ip < num_ep) {
                uint p = ReadBits(blk, pos, 1u);
                ep[ip].xyz = (ep[ip].xyz << 1u) | p;
                if (ab > 0u) ep[ip].w = (ep[ip].w << 1u) | p;
            }
        }
    } else if (spb != 0u) {
        [unroll] for (uint isub = 0u; isub < 3u; ++isub) {
            if (isub < ns) {
                uint p = ReadBits(blk, pos, 1u);
                ep[isub * 2u].xyz      = (ep[isub * 2u].xyz << 1u) | p;
                ep[isub * 2u + 1u].xyz = (ep[isub * 2u + 1u].xyz << 1u) | p;
            }
        }
    }

    [unroll] for (uint iq = 0u; iq < 6u; ++iq) {
        if (iq < num_ep) {
            ep[iq].x = UnquantizeBC7(ep[iq].x, c_prec);
            ep[iq].y = UnquantizeBC7(ep[iq].y, c_prec);
            ep[iq].z = UnquantizeBC7(ep[iq].z, c_prec);
            if (ab > 0u) ep[iq].w = UnquantizeBC7(ep[iq].w, a_prec);
        }
    }

    uint a2  = (ns == 2u) ? (kAnc[part] & 0xFu) : 16u;
    uint a32 = (ns == 3u) ? ((kAnc[part] >> 4u) & 0xFu) : 16u;
    uint a33 = (ns == 3u) ? ((kAnc[part] >> 8u) & 0xFu) : 16u;

    uint idx_base = pos;
    uint idx2_base = idx_base + 16u * ib - 1u;

    for (uint dy = 0u; dy < win_dim; ++dy) {
        for (uint dx = 0u; dx < win_dim; ++dx) {
            uint pidx = (ly0 + dy) * 4u + (lx0 + dx);
            uint subset = 0u;
            uint skipped = (pidx > 0u) ? 1u : 0u;
            bool is_anc = (pidx == 0u);
            if (ns == 2u) {
                subset = (kPart2[part] >> pidx) & 1u;
                if (pidx > a2) skipped += 1u;
                if (pidx == a2) is_anc = true;
            } else if (ns == 3u) {
                subset = (kPart3[part] >> (pidx * 2u)) & 3u;
                if (pidx > a32) skipped += 1u;
                if (pidx > a33) skipped += 1u;
                if (pidx == a32 || pidx == a33) is_anc = true;
            }

            uint c_bits = is_anc ? (ib - 1u) : ib;
            uint c_off  = idx_base + pidx * ib - skipped;
            uint idx1   = ReadBitsAt(blk, c_off, c_bits);

            uint wc = BC7Weight(ib, idx1);
            uint wa = wc;

            if (mode == 4u || mode == 5u) {
                uint ib2   = (mode == 4u) ? 3u : 2u;
                uint a_bits = (pidx == 0u) ? (ib2 - 1u) : ib2;
                uint a_off  = idx2_base + pidx * ib2 - ((pidx > 0u) ? 1u : 0u);
                uint idx2   = ReadBitsAt(blk, a_off, a_bits);
                uint w1 = BC7Weight(ib, idx1);
                uint w2 = BC7Weight(ib2, idx2);
                wc = (isb != 0u) ? w2 : w1;
                wa = (isb != 0u) ? w1 : w2;
            }

            uint4 e0 = ep[subset * 2u];
            uint4 e1 = ep[subset * 2u + 1u];
            uint3 rgb = ((64u - wc) * e0.xyz + wc * e1.xyz + 32u) >> 6u;
            uint  alp = ((64u - wa) * e0.w   + wa * e1.w   + 32u) >> 6u;

            uint4 px = uint4(rgb, alp);
            if (rot == 1u) px = uint4(px.w, px.y, px.z, px.x);
            else if (rot == 2u) px = uint4(px.x, px.w, px.z, px.y);
            else if (rot == 3u) px = uint4(px.x, px.y, px.w, px.z);

            sum_rgba += px;
        }
    }
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    uint ox = dtid.x;
    uint oy = dtid.y;
    if (ox >= LowW || oy >= StripOutH) return;

    uint bx  = (DivShift == 2u) ? ox : (ox >> 1u);
    uint by  = (DivShift == 2u) ? oy : (oy >> 1u);
    uint lx0 = (DivShift == 2u) ? 0u : ((ox & 1u) * 2u);
    uint ly0 = (DivShift == 2u) ? 0u : ((oy & 1u) * 2u);
    uint win = (DivShift == 2u) ? 4u : 2u;
    uint blk_bytes = (FormatKind == 1u || FormatKind == 4u) ? 8u : 16u;
    uint byte_off  = by * SrcCompactPitch + bx * blk_bytes;

    uint4 sum = uint4(0u, 0u, 0u, 0u);
    if (FormatKind == 7u) {
        uint4 blk = SrcBcnStrip.Load4(byte_off);
        DecodeBC7BlockSample(blk, lx0, ly0, win, sum);
    } else if (FormatKind == 1u || FormatKind == 4u) {
        uint2 blk2 = SrcBcnStrip.Load2(byte_off);
        for (uint dy = 0u; dy < win; ++dy) {
            for (uint dx = 0u; dx < win; ++dx) {
                uint pidx = (ly0 + dy) * 4u + (lx0 + dx);
                if (FormatKind == 1u) {
                    sum += DecodeBC1Px(blk2, pidx, true);
                } else {
                    uint v = DecodeBC4Val(blk2, pidx, IsSnorm != 0u);
                    sum += uint4(v, 0u, 0u, 255u);
                }
            }
        }
    } else {
        uint4 blk4 = SrcBcnStrip.Load4(byte_off);
        for (uint dy = 0u; dy < win; ++dy) {
            for (uint dx = 0u; dx < win; ++dx) {
                uint pidx = (ly0 + dy) * 4u + (lx0 + dx);
                if (FormatKind == 2u) {
                    uint aw = (pidx < 8u) ? blk4.x : blk4.y;
                    uint a4 = (aw >> ((pidx & 7u) * 4u)) & 0xFu;
                    uint a8 = (a4 << 4u) | a4;
                    uint4 rgb = DecodeBC1Px(uint2(blk4.z, blk4.w), pidx, false);
                    sum += uint4(rgb.xyz, a8);
                } else if (FormatKind == 3u) {
                    uint a8  = DecodeBC4Val(uint2(blk4.x, blk4.y), pidx, false);
                    uint4 rgb = DecodeBC1Px(uint2(blk4.z, blk4.w), pidx, false);
                    sum += uint4(rgb.xyz, a8);
                } else {
                    uint c0 = DecodeBC4Val(uint2(blk4.x, blk4.y), pidx, IsSnorm != 0u);
                    uint c1 = DecodeBC4Val(uint2(blk4.z, blk4.w), pidx, IsSnorm != 0u);
                    sum += uint4(c0, c1, 0u, 255u);
                }
            }
        }
    }

    uint4 avg = (DivShift == 2u) ? ((sum + 8u) >> 4u) : ((sum + 2u) >> 2u);
    uint packed = (avg.x & 0xFFu)
        | ((avg.y & 0xFFu) << 8u)
        | ((avg.z & 0xFFu) << 16u)
        | ((avg.w & 0xFFu) << 24u);
    DecodedRgba.Store((oy * LowW + ox) * 4u, packed);
}
)HLSL";

} // namespace vstc::shaders
