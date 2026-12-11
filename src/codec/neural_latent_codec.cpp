// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Neural Latent Micro-Network Codec Implementation
// ═══════════════════════════════════════════════════════════════════
#include "codec/neural_latent_codec.h"

#include <immintrin.h>
#include <lz4.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "codec/cpu_parallel.h"

namespace vstc {

namespace {

inline int32_t Pack4Int8(int8_t a, int8_t b, int8_t c, int8_t d) noexcept {
    const uint32_t ua = static_cast<uint8_t>(a);
    const uint32_t ub = static_cast<uint8_t>(b);
    const uint32_t uc = static_cast<uint8_t>(c);
    const uint32_t ud = static_cast<uint8_t>(d);
    return static_cast<int32_t>(ua | (ub << 8) | (uc << 16) | (ud << 24));
}

inline int8_t UnpackInt8(int32_t packed, int lane) noexcept {
    return static_cast<int8_t>((static_cast<uint32_t>(packed) >> (lane * 8)) & 0xFFu);
}

inline uint8_t ClampByte(int32_t v) noexcept {
    return static_cast<uint8_t>(std::clamp<int32_t>(v, 0, 255));
}

inline int8_t ClampS8(int32_t v) noexcept {
    return static_cast<int8_t>(std::clamp<int32_t>(v, -127, 127));
}

uint32_t Align4(uint32_t v) noexcept { return (v + 3u) & ~3u; }

// Fit dominant orthonormal 4x4 color eigenvector basis via power iteration + deflation
// across sampled normalized pixels; returns orthonormal matrix U where z = U^T * r, r_hat = U * z.
void LearnOrthonormalBasis4x4(
    const float cov[4][4],
    float       U[4][4])
{
    float A[4][4]{};
    std::memcpy(A, cov, sizeof(A));

    // Seed orthogonal vectors slightly asymmetrically so constant diagonal still produces identity
    constexpr float kInit[4][4] = {
        {1.0f, 0.25f, 0.12f, 0.05f},
        {0.05f, 1.0f, 0.25f, 0.12f},
        {0.12f, 0.05f, 1.0f, 0.25f},
        {0.25f, 0.12f, 0.05f, 1.0f},
    };

    for (int col = 0; col < 4; ++col) {
        float v[4]{kInit[col][0], kInit[col][1], kInit[col][2], kInit[col][3]};
        for (int it = 0; it < 16; ++it) {
            float w[4]{};
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) w[r] += A[r][c] * v[c];
            }
            for (int prev = 0; prev < col; ++prev) {
                float dot = 0.0f;
                for (int r = 0; r < 4; ++r) dot += w[r] * U[r][prev];
                for (int r = 0; r < 4; ++r) w[r] -= dot * U[r][prev];
            }
            float norm2 = 0.0f;
            for (int r = 0; r < 4; ++r) norm2 += w[r] * w[r];
            if (norm2 < 1e-10f) {
                for (int r = 0; r < 4; ++r) v[r] = (r == col) ? 1.0f : 0.0f;
                for (int prev = 0; prev < col; ++prev) {
                    float dot = 0.0f;
                    for (int r = 0; r < 4; ++r) dot += v[r] * U[r][prev];
                    for (int r = 0; r < 4; ++r) v[r] -= dot * U[r][prev];
                }
                norm2 = 0.0f;
                for (int r = 0; r < 4; ++r) norm2 += v[r] * v[r];
            }
            const float inv = 1.0f / std::sqrt(std::max(norm2, 1e-12f));
            for (int r = 0; r < 4; ++r) v[r] = w[r] * inv;
        }
        for (int r = 0; r < 4; ++r) U[r][col] = v[r];
    }
}

void EvalMlpPixel(
    const VnlGpuHeader& hdr,
    const int32_t       z_q8[4],
    int32_t             out_r_q6[4]) noexcept
{
    int32_t h[8]{};
    for (int i = 0; i < 8; ++i) {
        int32_t acc = hdr.b1[i];
        for (int k = 0; k < 4; ++k) {
            acc += static_cast<int32_t>(UnpackInt8(hdr.w1_packed[i], k)) * z_q8[k];
        }
        // Layer 1 Q6 * Q7 -> >> 6 => Q7 activation clamped [0..16383]
        h[i] = std::max<int32_t>(0, acc >> 6);
    }

    for (int c = 0; c < 4; ++c) {
        int32_t acc = hdr.b2[c];
        for (int i = 0; i < 8; ++i) {
            const int8_t w = UnpackInt8(hdr.w2_packed[c * 2 + (i / 4)], i & 3);
            acc += static_cast<int32_t>(w) * h[i];
        }
        // Result in [-16384..16384] normalized fixed-point matching input scale
        out_r_q6[c] = acc >> 6;
    }
}

} // namespace

bool CompressRGBA8ToNeuralLatent(
    uint32_t              width,
    uint32_t              height,
    const uint8_t*        rgba,
    std::vector<uint8_t>& out_payload)
{
    if (!rgba || width == 0 || height == 0) return false;

    const uint32_t tile_cols = (width + 15u) / 16u;
    const uint32_t tile_rows = (height + 15u) / 16u;
    const uint32_t latent_w  = (width + 3u) / 4u;
    const uint32_t latent_h  = (height + 3u) / 4u;

    const uint32_t tile_count     = tile_cols * tile_rows;
    const uint32_t latent_count   = latent_w * latent_h;
    const uint32_t gain_words     = (latent_count + 3u) / 4u;
    const uint32_t residual_words = (width * height + 15u) / 16u;

    VnlGpuHeader hdr{};
    hdr.magic           = kVnlMagic;
    hdr.width           = width;
    hdr.height          = height;
    hdr.tile_cols       = tile_cols;
    hdr.tile_rows       = tile_rows;
    hdr.latent_w        = latent_w;
    hdr.latent_h        = latent_h;
    hdr.tile_offset     = sizeof(VnlGpuHeader);
    hdr.latent_offset   = Align4(hdr.tile_offset + tile_count * sizeof(VnlTileMeta));
    hdr.gain_offset     = Align4(hdr.latent_offset + latent_count * sizeof(uint32_t));
    hdr.residual_offset = Align4(hdr.gain_offset + gain_words * sizeof(uint32_t));
    hdr.total_gpu_bytes = Align4(hdr.residual_offset + residual_words * sizeof(uint32_t));

    std::vector<uint8_t> gpu_blob(hdr.total_gpu_bytes, 0);
    auto* tiles     = reinterpret_cast<VnlTileMeta*>(gpu_blob.data() + hdr.tile_offset);
    auto* latents   = reinterpret_cast<uint32_t*>(gpu_blob.data() + hdr.latent_offset);
    auto* gains     = reinterpret_cast<uint32_t*>(gpu_blob.data() + hdr.gain_offset);
    auto* residuals = reinterpret_cast<uint32_t*>(gpu_blob.data() + hdr.residual_offset);

    // 1. Fit per-tile RGBA affine frames and gather normalized covariance for learned MLP weights
    float cov[4][4]{};
    uint64_t cov_samples = 0;

    for (uint32_t ty = 0; ty < tile_rows; ++ty) {
        for (uint32_t tx = 0; tx < tile_cols; ++tx) {
            uint8_t mn[4]{255, 255, 255, 255}, mx[4]{0, 0, 0, 0};
            uint64_t sum[4]{0, 0, 0, 0};
            uint32_t px_count = 0;

            const uint32_t y0 = ty * 16u, y1 = std::min(y0 + 16u, height);
            const uint32_t x0 = tx * 16u, x1 = std::min(x0 + 16u, width);
            for (uint32_t y = y0; y < y1; ++y) {
                for (uint32_t x = x0; x < x1; ++x) {
                    const uint8_t* p = rgba + (static_cast<std::size_t>(y) * width + x) * 4u;
                    for (int c = 0; c < 4; ++c) {
                        mn[c] = std::min(mn[c], p[c]);
                        mx[c] = std::max(mx[c], p[c]);
                        sum[c] += p[c];
                    }
                    ++px_count;
                }
            }

            auto& meta = tiles[ty * tile_cols + tx];
            float hr[4]{};
            for (int c = 0; c < 4; ++c) {
                const int mid = (static_cast<int>(mn[c]) + static_cast<int>(mx[c])) / 2;
                const int half = std::max(1, (static_cast<int>(mx[c]) - static_cast<int>(mn[c]) + 1) / 2);
                meta.mean_rgba[c]  = static_cast<uint8_t>(mid);
                meta.half_range[c] = (mn[c] == mx[c]) ? 0 : static_cast<uint8_t>(std::min(255, half));
                hr[c] = (meta.half_range[c] > 0) ? static_cast<float>(meta.half_range[c]) : 1.0f;
            }

            // Compute normalized covariance & dominant local luma detail direction inside tile
            float tile_cov[4][4]{};
            for (uint32_t y = y0; y < y1; ++y) {
                for (uint32_t x = x0; x < x1; ++x) {
                    const uint8_t* p = rgba + (static_cast<std::size_t>(y) * width + x) * 4u;
                    float n[4]{};
                    for (int c = 0; c < 4; ++c) {
                        n[c] = (static_cast<float>(p[c]) - static_cast<float>(meta.mean_rgba[c])) / hr[c];
                    }
                    for (int r = 0; r < 4; ++r) {
                        for (int c = 0; c < 4; ++c) {
                            tile_cov[r][c] += n[r] * n[c];
                            cov[r][c] += n[r] * n[c];
                        }
                    }
                    ++cov_samples;
                }
            }
            // Principal axis inside tile via 6 iterations for 2-bit residual axis
            float ax[4]{0.5f, 0.5f, 0.5f, 0.0f};
            for (int it = 0; it < 6; ++it) {
                float w[4]{};
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 4; ++c)
                        w[r] += tile_cov[r][c] * ax[c];
                const float norm2 = w[0]*w[0] + w[1]*w[1] + w[2]*w[2] + w[3]*w[3];
                if (norm2 < 1e-8f) break;
                const float inv = 1.0f / std::sqrt(norm2);
                for (int r = 0; r < 4; ++r) ax[r] = w[r] * inv;
            }
            for (int c = 0; c < 4; ++c) {
                meta.detail_axis[c] = ClampS8(static_cast<int32_t>(std::lround(ax[c] * 127.0f)));
            }
            meta.axis_gain = 128;
            meta.flags = 0;
        }
    }

    // 2. Train quantized 2-layer INT8 neural basis MLP (4 -> 8 -> 4) from texture covariance
    if (cov_samples > 0) {
        const float inv_n = 1.0f / static_cast<float>(cov_samples);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                cov[r][c] *= inv_n;
    }

    float U[4][4]{};
    LearnOrthonormalBasis4x4(cov, U);

    // Encode linear-piecewise INT8 MLP: h[0..3]=ReLU(+z*64), h[4..7]=ReLU(-z*64), y = U * (h[0..3]-h[4..7])
    // Because both signs sit inside the ReLU hidden layer, arbitrary learned U weights map linearly & non-linearly cleanly.
    for (int k = 0; k < 4; ++k) {
        int8_t pos_row[4]{}, neg_row[4]{};
        pos_row[k] = 64;
        neg_row[k] = -64;
        hdr.w1_packed[k + 0] = Pack4Int8(pos_row[0], pos_row[1], pos_row[2], pos_row[3]);
        hdr.w1_packed[k + 4] = Pack4Int8(neg_row[0], neg_row[1], neg_row[2], neg_row[3]);
        hdr.b1[k + 0] = 0;
        hdr.b1[k + 4] = 0;
    }
    for (int c = 0; c < 4; ++c) {
        int8_t wpos[4]{}, wneg[4]{};
        for (int k = 0; k < 4; ++k) {
            const float q = std::clamp(U[c][k] * 64.0f, -127.0f, 127.0f);
            wpos[k] = ClampS8(static_cast<int32_t>(std::lround(q)));
            wneg[k] = ClampS8(static_cast<int32_t>(std::lround(-q)));
        }
        hdr.w2_packed[c * 2 + 0] = Pack4Int8(wpos[0], wpos[1], wpos[2], wpos[3]);
        hdr.w2_packed[c * 2 + 1] = Pack4Int8(wneg[0], wneg[1], wneg[2], wneg[3]);
        hdr.b2[c] = 0;
    }

    // 3. Project each 4x4 block's center average into 4D neural latent vector Z (int8 x 4)
    for (uint32_t ly = 0; ly < latent_h; ++ly) {
        for (uint32_t lx = 0; lx < latent_w; ++lx) {
            const uint32_t x0 = lx * 4u, x1 = std::min(x0 + 4u, width);
            const uint32_t y0 = ly * 4u, y1 = std::min(y0 + 4u, height);
            const uint32_t tx = std::min(x0 / 16u, tile_cols - 1u);
            const uint32_t ty = std::min(y0 / 16u, tile_rows - 1u);
            const auto& meta = tiles[ty * tile_cols + tx];

            float avg_n[4]{};
            uint32_t cnt = 0;
            for (uint32_t y = y0; y < y1; ++y) {
                for (uint32_t x = x0; x < x1; ++x) {
                    const uint8_t* p = rgba + (static_cast<std::size_t>(y) * width + x) * 4u;
                    for (int c = 0; c < 4; ++c) {
                        const float hr = (meta.half_range[c] > 0) ? static_cast<float>(meta.half_range[c]) : 1.0f;
                        avg_n[c] += (static_cast<float>(p[c]) - static_cast<float>(meta.mean_rgba[c])) / hr;
                    }
                    ++cnt;
                }
            }
            if (cnt > 0) {
                for (int c = 0; c < 4; ++c) avg_n[c] /= static_cast<float>(cnt);
            }

            // Encode in latent domain matching exact U transpose; scale Q6 fits [-127..127]
            int8_t z[4]{};
            for (int k = 0; k < 4; ++k) {
                float zk = 0.0f;
                for (int c = 0; c < 4; ++c) zk += U[c][k] * avg_n[c];
                z[k] = ClampS8(static_cast<int32_t>(std::lround(zk * 64.0f)));
            }
            latents[ly * latent_w + lx] = static_cast<uint32_t>(Pack4Int8(z[0], z[1], z[2], z[3]));
        }
    }

    // 4. Compute exact bilinear base prediction per pixel, extract 2-bit residual along tile detail axis
    struct BilinearLut1D {
        int i0;
        int i1;
        int w;
        int w_inv;
    };
    auto build_lut = [](uint32_t dim, uint32_t latent_dim) {
        std::vector<BilinearLut1D> lut(dim);
        for (uint32_t p = 0; p < dim; ++p) {
            const float f = (static_cast<float>(p) + 0.5f) * 0.25f - 0.5f;
            const int i0 = std::clamp<int>(static_cast<int>(std::floor(f)), 0, static_cast<int>(latent_dim) - 1);
            const int i1 = std::min<int>(i0 + 1, static_cast<int>(latent_dim) - 1);
            const int w  = std::clamp<int>(static_cast<int>(std::lround((f - static_cast<float>(i0)) * 256.0f)), 0, 256);
            lut[p] = {i0, i1, w, 256 - w};
        }
        return lut;
    };
    const std::vector<BilinearLut1D> x_lut = build_lut(width, latent_w);
    const std::vector<BilinearLut1D> y_lut = build_lut(height, latent_h);

    int32_t w1_u[8][4]{};
    int32_t b1_u[8]{};
    int32_t w2_u[4][8]{};
    int32_t b2_u[4]{};
    for (int i = 0; i < 8; ++i) {
        b1_u[i] = hdr.b1[i];
        for (int k = 0; k < 4; ++k) w1_u[i][k] = UnpackInt8(hdr.w1_packed[i], k);
    }
    for (int c = 0; c < 4; ++c) {
        b2_u[c] = hdr.b2[c];
        for (int i = 0; i < 8; ++i) w2_u[c][i] = UnpackInt8(hdr.w2_packed[c * 2 + (i / 4)], i & 3);
    }

    for (uint32_t ly = 0; ly < latent_h; ++ly) {
        const uint32_t y0 = ly * 4u, y1 = std::min(y0 + 4u, height);
        const uint32_t ty = std::min(y0 / 16u, tile_rows - 1u);
        for (uint32_t lx = 0; lx < latent_w; ++lx) {
            const uint32_t x0 = lx * 4u, x1 = std::min(x0 + 4u, width);
            const uint32_t tx = std::min(x0 / 16u, tile_cols - 1u);
            const auto& meta = tiles[ty * tile_cols + tx];

            const float ax[4] = {
                static_cast<float>(meta.detail_axis[0]) / 127.0f,
                static_cast<float>(meta.detail_axis[1]) / 127.0f,
                static_cast<float>(meta.detail_axis[2]) / 127.0f,
                static_cast<float>(meta.detail_axis[3]) / 127.0f,
            };
            const float den = ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2] + ax[3] * ax[3];
            const bool valid_den = (den > 1e-4f);
            const int mean_i[4] = {
                meta.mean_rgba[0], meta.mean_rgba[1], meta.mean_rgba[2], meta.mean_rgba[3]
            };
            const int half_i[4] = {
                meta.half_range[0], meta.half_range[1], meta.half_range[2], meta.half_range[3]
            };

            float max_proj = 0.0f;
            float proj[16]{};
            int   pidx = 0;
            for (uint32_t y = y0; y < y1; ++y) {
                const BilinearLut1D& yl = y_lut[y];
                const uint32_t* lat_row0 = latents + static_cast<std::size_t>(yl.i0) * latent_w;
                const uint32_t* lat_row1 = latents + static_cast<std::size_t>(yl.i1) * latent_w;
                const uint8_t*  rgba_row = rgba + static_cast<std::size_t>(y) * width * 4u;

                for (uint32_t x = x0; x < x1; ++x) {
                    const BilinearLut1D& xl = x_lut[x];
                    const uint32_t p00 = lat_row0[xl.i0];
                    const uint32_t p10 = lat_row0[xl.i1];
                    const uint32_t p01 = lat_row1[xl.i0];
                    const uint32_t p11 = lat_row1[xl.i1];

                    int32_t z_q8[4]{};
                    for (int c = 0; c < 4; ++c) {
                        const int v00 = static_cast<int8_t>((p00 >> (c * 8)) & 0xFFu);
                        const int v10 = static_cast<int8_t>((p10 >> (c * 8)) & 0xFFu);
                        const int v01 = static_cast<int8_t>((p01 >> (c * 8)) & 0xFFu);
                        const int v11 = static_cast<int8_t>((p11 >> (c * 8)) & 0xFFu);
                        const int top = v00 * xl.w_inv + v10 * xl.w;
                        const int bot = v01 * xl.w_inv + v11 * xl.w;
                        z_q8[c] = (top * yl.w_inv + bot * yl.w) >> 16;
                    }

                    int32_t h[8]{};
                    for (int i = 0; i < 8; ++i) {
                        const int32_t acc = b1_u[i] +
                            w1_u[i][0] * z_q8[0] + w1_u[i][1] * z_q8[1] +
                            w1_u[i][2] * z_q8[2] + w1_u[i][3] * z_q8[3];
                        h[i] = std::max<int32_t>(0, acc >> 6);
                    }
                    int32_t r_q6[4]{};
                    for (int c = 0; c < 4; ++c) {
                        const int32_t acc = b2_u[c] +
                            w2_u[c][0] * h[0] + w2_u[c][1] * h[1] + w2_u[c][2] * h[2] + w2_u[c][3] * h[3] +
                            w2_u[c][4] * h[4] + w2_u[c][5] * h[5] + w2_u[c][6] * h[6] + w2_u[c][7] * h[7];
                        r_q6[c] = acc >> 6;
                    }

                    const uint8_t* p = rgba_row + static_cast<std::size_t>(x) * 4u;
                    float num = 0.0f;
                    for (int c = 0; c < 4; ++c) {
                        const int base_v = mean_i[c] + ((r_q6[c] * half_i[c]) >> 6);
                        const float err = static_cast<float>(static_cast<int>(p[c]) - base_v);
                        num += err * ax[c];
                    }
                    const float pr = valid_den ? (num / den) : 0.0f;
                    proj[pidx++] = pr;
                    max_proj = std::max(max_proj, std::fabs(pr));
                }
            }

            // Encode block detail gain as uint8 step unit (half of max_proj/1.5)
            const uint32_t gain_step = static_cast<uint32_t>(std::clamp<int>(
                static_cast<int>(std::lround(max_proj / 1.5f)), 0, 255));
            const uint32_t b_idx = ly * latent_w + lx;
            gains[b_idx / 4u] |= (gain_step << ((b_idx & 3u) * 8u));

            // Quantize per-texel residual into 2-bit symmetric levels {-3, -1, +1, +3}/2 * step
            constexpr float kLevels[4] = {-1.5f, -0.5f, 0.5f, 1.5f};
            const float step_f = static_cast<float>(std::max<uint32_t>(gain_step, 1u));
            const float lvls[4] = {
                kLevels[0] * step_f, kLevels[1] * step_f,
                kLevels[2] * step_f, kLevels[3] * step_f
            };
            pidx = 0;
            for (uint32_t y = y0; y < y1; ++y) {
                for (uint32_t x = x0; x < x1; ++x) {
                    const float pr = proj[pidx++];
                    uint32_t best_q = 0;
                    float best_d = 1e9f;
                    for (uint32_t q = 0; q < 4u; ++q) {
                        const float d = std::fabs(pr - lvls[q]);
                        if (d < best_d) { best_d = d; best_q = q; }
                    }
                    const uint32_t linear_px = y * width + x;
                    residuals[linear_px / 16u] |= (best_q << ((linear_px & 15u) * 2u));
                }
            }
        }
    }

    std::memcpy(gpu_blob.data(), &hdr, sizeof(hdr));

    const int max_lz4 = ::LZ4_compressBound(static_cast<int>(gpu_blob.size()));
    if (max_lz4 <= 0) return false;

    out_payload.resize(sizeof(VnlCompressedHeader) + static_cast<std::size_t>(max_lz4));
    const int comp = ::LZ4_compress_default(
        reinterpret_cast<const char*>(gpu_blob.data()),
        reinterpret_cast<char*>(out_payload.data() + sizeof(VnlCompressedHeader)),
        static_cast<int>(gpu_blob.size()),
        max_lz4);
    if (comp <= 0) return false;

    VnlCompressedHeader comp_hdr{};
    comp_hdr.magic                  = kVnlMagic;
    comp_hdr.width                  = width;
    comp_hdr.height                 = height;
    comp_hdr.uncompressed_gpu_bytes = hdr.total_gpu_bytes;
    comp_hdr.compressed_bytes       = static_cast<uint32_t>(comp);
    std::memcpy(out_payload.data(), &comp_hdr, sizeof(comp_hdr));
    out_payload.resize(sizeof(VnlCompressedHeader) + static_cast<std::size_t>(comp));
    return true;
}

bool UnpackNeuralLatentToGpuBlob(
    const uint8_t*        payload,
    uint32_t              payload_size,
    std::vector<uint8_t>& out_gpu_blob,
    VnlGpuHeader&         out_header)
{
    if (!payload || payload_size < sizeof(VnlCompressedHeader)) return false;
    VnlCompressedHeader comp_hdr{};
    std::memcpy(&comp_hdr, payload, sizeof(comp_hdr));
    if (comp_hdr.magic != kVnlMagic ||
        comp_hdr.uncompressed_gpu_bytes < sizeof(VnlGpuHeader) ||
        comp_hdr.uncompressed_gpu_bytes > 64u * 1024u * 1024u ||
        sizeof(VnlCompressedHeader) + comp_hdr.compressed_bytes > payload_size)
    {
        return false;
    }

    out_gpu_blob.resize(comp_hdr.uncompressed_gpu_bytes);
    const int dec = ::LZ4_decompress_safe(
        reinterpret_cast<const char*>(payload + sizeof(VnlCompressedHeader)),
        reinterpret_cast<char*>(out_gpu_blob.data()),
        static_cast<int>(comp_hdr.compressed_bytes),
        static_cast<int>(comp_hdr.uncompressed_gpu_bytes));
    if (dec != static_cast<int>(comp_hdr.uncompressed_gpu_bytes)) {
        return false;
    }

    std::memcpy(&out_header, out_gpu_blob.data(), sizeof(VnlGpuHeader));
    return out_header.magic == kVnlMagic &&
           out_header.total_gpu_bytes == comp_hdr.uncompressed_gpu_bytes;
}

bool DecodeNeuralLatentGpuBlobCPU(
    const uint8_t*        gpu_blob,
    uint32_t              blob_size,
    std::vector<uint8_t>& out_rgba)
{
    if (!gpu_blob || blob_size < sizeof(VnlGpuHeader)) return false;
    VnlGpuHeader hdr{};
    std::memcpy(&hdr, gpu_blob, sizeof(hdr));
    if (hdr.magic != kVnlMagic || hdr.total_gpu_bytes > blob_size || hdr.width == 0 || hdr.height == 0)
        return false;

    const auto* tiles     = reinterpret_cast<const VnlTileMeta*>(gpu_blob + hdr.tile_offset);
    const auto* latents   = reinterpret_cast<const uint32_t*>(gpu_blob + hdr.latent_offset);
    const auto* gains     = reinterpret_cast<const uint32_t*>(gpu_blob + hdr.gain_offset);
    const auto* residuals = reinterpret_cast<const uint32_t*>(gpu_blob + hdr.residual_offset);

    out_rgba.resize(static_cast<std::size_t>(hdr.width) * hdr.height * 4u);
    constexpr int32_t kResMul2[4] = {-3, -1, 1, 3};

    for (uint32_t y = 0; y < hdr.height; ++y) {
        for (uint32_t x = 0; x < hdr.width; ++x) {
            const uint32_t tx = std::min(x / 16u, hdr.tile_cols - 1u);
            const uint32_t ty = std::min(y / 16u, hdr.tile_rows - 1u);
            const auto& meta = tiles[ty * hdr.tile_cols + tx];

            // Bilinear latent sampling (exact integer fixed-point weights matching HLSL)
            const int32_t px_q2 = static_cast<int32_t>(x) * 64 + 32 - 128; // (x+0.5)*0.25 - 0.5 in Q8
            const int32_t py_q2 = static_cast<int32_t>(y) * 64 + 32 - 128;
            const int32_t x0 = std::clamp<int32_t>(px_q2 >= 0 ? (px_q2 >> 8) : 0, 0, static_cast<int32_t>(hdr.latent_w) - 1);
            const int32_t y0 = std::clamp<int32_t>(py_q2 >= 0 ? (py_q2 >> 8) : 0, 0, static_cast<int32_t>(hdr.latent_h) - 1);
            const int32_t x1 = std::min<int32_t>(x0 + 1, static_cast<int32_t>(hdr.latent_w) - 1);
            const int32_t y1 = std::min<int32_t>(y0 + 1, static_cast<int32_t>(hdr.latent_h) - 1);
            const int32_t wx = std::clamp<int32_t>(px_q2 - (x0 << 8), 0, 256);
            const int32_t wy = std::clamp<int32_t>(py_q2 - (y0 << 8), 0, 256);

            const uint32_t p00 = latents[y0 * hdr.latent_w + x0];
            const uint32_t p10 = latents[y0 * hdr.latent_w + x1];
            const uint32_t p01 = latents[y1 * hdr.latent_w + x0];
            const uint32_t p11 = latents[y1 * hdr.latent_w + x1];

            int32_t z_q8[4]{};
            for (int c = 0; c < 4; ++c) {
                const int32_t v00 = static_cast<int8_t>((p00 >> (c * 8)) & 0xFFu);
                const int32_t v10 = static_cast<int8_t>((p10 >> (c * 8)) & 0xFFu);
                const int32_t v01 = static_cast<int8_t>((p01 >> (c * 8)) & 0xFFu);
                const int32_t v11 = static_cast<int8_t>((p11 >> (c * 8)) & 0xFFu);
                const int32_t top = v00 * (256 - wx) + v10 * wx;
                const int32_t bot = v01 * (256 - wx) + v11 * wx;
                z_q8[c] = (top * (256 - wy) + bot * wy) >> 16;
            }

            int32_t r_q6[4]{};
            EvalMlpPixel(hdr, z_q8, r_q6);

            const uint32_t lx = std::min(x / 4u, hdr.latent_w - 1u);
            const uint32_t ly = std::min(y / 4u, hdr.latent_h - 1u);
            const uint32_t b_idx = ly * hdr.latent_w + lx;
            const uint32_t gain_step = (gains[b_idx / 4u] >> ((b_idx & 3u) * 8u)) & 0xFFu;
            const uint32_t lin = y * hdr.width + x;
            const uint32_t q2 = (residuals[lin / 16u] >> ((lin & 15u) * 2u)) & 3u;

            uint8_t* out = out_rgba.data() + static_cast<std::size_t>(lin) * 4u;
            for (int c = 0; c < 4; ++c) {
                const int32_t base_v = static_cast<int32_t>(meta.mean_rgba[c]) +
                    ((r_q6[c] * static_cast<int32_t>(meta.half_range[c])) >> 6);
                const int32_t res_delta = (static_cast<int32_t>(meta.detail_axis[c]) *
                    static_cast<int32_t>(gain_step) * kResMul2[q2]) >> 8;
                out[c] = ClampByte(base_v + res_delta);
            }
        }
    }
    return true;
}

bool DecodeNeuralLatentGpuBlobFast(
    const uint8_t*        gpu_blob,
    uint32_t              blob_size,
    std::vector<uint8_t>& out_rgba)
{
    if (!gpu_blob || blob_size < sizeof(VnlGpuHeader)) return false;
    VnlGpuHeader hdr{};
    std::memcpy(&hdr, gpu_blob, sizeof(hdr));
    if (hdr.magic != kVnlMagic || hdr.total_gpu_bytes > blob_size || hdr.width == 0 || hdr.height == 0)
        return false;

    const auto* tiles     = reinterpret_cast<const VnlTileMeta*>(gpu_blob + hdr.tile_offset);
    const auto* latents   = reinterpret_cast<const uint32_t*>(gpu_blob + hdr.latent_offset);
    const auto* gains     = reinterpret_cast<const uint32_t*>(gpu_blob + hdr.gain_offset);
    const auto* residuals = reinterpret_cast<const uint32_t*>(gpu_blob + hdr.residual_offset);

    out_rgba.resize(static_cast<std::size_t>(hdr.width) * hdr.height * 4u);

    // Unpack INT8 MLP weights into 32-bit int constants once
    int32_t w1[8][4]{};
    for (int i = 0; i < 8; ++i) {
        for (int k = 0; k < 4; ++k) w1[i][k] = static_cast<int32_t>(UnpackInt8(hdr.w1_packed[i], k));
    }
    int32_t w2[4][8]{};
    for (int c = 0; c < 4; ++c) {
        for (int i = 0; i < 8; ++i) {
            w2[c][i] = static_cast<int32_t>(UnpackInt8(hdr.w2_packed[c * 2 + (i / 4)], i & 3));
        }
    }

    const bool use_avx2 = CpuHasAVX2();
    constexpr int32_t kResMul2[4] = {-3, -1, 1, 3};

    auto decode_rows = [&](uint32_t y_beg, uint32_t y_end) {
        const __m256i v_zero = _mm256_setzero_si256();
        const __m256i v_255  = _mm256_set1_epi32(255);

        for (uint32_t y = y_beg; y < y_end; ++y) {
            const uint32_t ty = std::min(y / 16u, hdr.tile_cols > 0 ? hdr.tile_rows - 1u : 0u);
            const VnlTileMeta* row_tiles = tiles + static_cast<std::size_t>(ty) * hdr.tile_cols;

            const int32_t py_q2 = static_cast<int32_t>(y) * 64 + 32 - 128;
            const int32_t y0 = std::clamp<int32_t>(py_q2 >= 0 ? (py_q2 >> 8) : 0, 0, static_cast<int32_t>(hdr.latent_h) - 1);
            const int32_t y1 = std::min<int32_t>(y0 + 1, static_cast<int32_t>(hdr.latent_h) - 1);
            const int32_t wy = std::clamp<int32_t>(py_q2 - (y0 << 8), 0, 256);
            const int32_t inv_wy = 256 - wy;

            const uint32_t* lat_row0 = latents + static_cast<std::size_t>(y0) * hdr.latent_w;
            const uint32_t* lat_row1 = latents + static_cast<std::size_t>(y1) * hdr.latent_w;
            const uint32_t ly = std::min(y / 4u, hdr.latent_h - 1u);
            const uint32_t gain_row_base = ly * hdr.latent_w;
            const uint32_t lin_row_base  = y * hdr.width;
            uint8_t* out_row = out_rgba.data() + static_cast<std::size_t>(lin_row_base) * 4u;

            uint32_t x = 0;
            if (use_avx2 && hdr.width >= 16u) {
                // Process 16-pixel aligned tile chunks (shares constant tile meta across all 16 pixels!)
                for (; x + 16u <= hdr.width; x += 16u) {
                    const uint32_t tx = std::min(x / 16u, hdr.tile_cols - 1u);
                    const VnlTileMeta& meta = row_tiles[tx];
                    const __m256i v_mean0 = _mm256_set1_epi32(meta.mean_rgba[0]);
                    const __m256i v_mean1 = _mm256_set1_epi32(meta.mean_rgba[1]);
                    const __m256i v_mean2 = _mm256_set1_epi32(meta.mean_rgba[2]);
                    const __m256i v_mean3 = _mm256_set1_epi32(meta.mean_rgba[3]);
                    const __m256i v_half0 = _mm256_set1_epi32(meta.half_range[0]);
                    const __m256i v_half1 = _mm256_set1_epi32(meta.half_range[1]);
                    const __m256i v_half2 = _mm256_set1_epi32(meta.half_range[2]);
                    const __m256i v_half3 = _mm256_set1_epi32(meta.half_range[3]);
                    const __m256i v_ax0   = _mm256_set1_epi32(meta.detail_axis[0]);
                    const __m256i v_ax1   = _mm256_set1_epi32(meta.detail_axis[1]);
                    const __m256i v_ax2   = _mm256_set1_epi32(meta.detail_axis[2]);
                    const __m256i v_ax3   = _mm256_set1_epi32(meta.detail_axis[3]);

                    for (uint32_t sub = 0u; sub < 16u; sub += 8u) {
                        const uint32_t xb = x + sub;
                        alignas(32) int32_t z_arr[4][8]{};
                        alignas(32) int32_t gmul_arr[8]{};

                        for (uint32_t k = 0u; k < 8u; ++k) {
                            const uint32_t cx = xb + k;
                            const int32_t px_q2 = static_cast<int32_t>(cx) * 64 + 32 - 128;
                            const int32_t x0 = std::clamp<int32_t>(px_q2 >= 0 ? (px_q2 >> 8) : 0, 0, static_cast<int32_t>(hdr.latent_w) - 1);
                            const int32_t x1 = std::min<int32_t>(x0 + 1, static_cast<int32_t>(hdr.latent_w) - 1);
                            const int32_t wx = std::clamp<int32_t>(px_q2 - (x0 << 8), 0, 256);
                            const int32_t inv_wx = 256 - wx;

                            const uint32_t p00 = lat_row0[x0], p10 = lat_row0[x1];
                            const uint32_t p01 = lat_row1[x0], p11 = lat_row1[x1];
                            for (int c = 0; c < 4; ++c) {
                                const int32_t v00 = static_cast<int8_t>((p00 >> (c * 8)) & 0xFFu);
                                const int32_t v10 = static_cast<int8_t>((p10 >> (c * 8)) & 0xFFu);
                                const int32_t v01 = static_cast<int8_t>((p01 >> (c * 8)) & 0xFFu);
                                const int32_t v11 = static_cast<int8_t>((p11 >> (c * 8)) & 0xFFu);
                                const int32_t top = v00 * inv_wx + v10 * wx;
                                const int32_t bot = v01 * inv_wx + v11 * wx;
                                z_arr[c][k] = (top * inv_wy + bot * wy) >> 16;
                            }

                            const uint32_t lx = std::min(cx / 4u, hdr.latent_w - 1u);
                            const uint32_t b_idx = gain_row_base + lx;
                            const uint32_t gain_step = (gains[b_idx / 4u] >> ((b_idx & 3u) * 8u)) & 0xFFu;
                            const uint32_t lin = lin_row_base + cx;
                            const uint32_t q2 = (residuals[lin / 16u] >> ((lin & 15u) * 2u)) & 3u;
                            gmul_arr[k] = static_cast<int32_t>(gain_step) * kResMul2[q2];
                        }

                        const __m256i vz0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(z_arr[0]));
                        const __m256i vz1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(z_arr[1]));
                        const __m256i vz2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(z_arr[2]));
                        const __m256i vz3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(z_arr[3]));

                        __m256i vh[8];
                        for (int i = 0; i < 8; ++i) {
                            __m256i acc = _mm256_set1_epi32(hdr.b1[i]);
                            acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(_mm256_set1_epi32(w1[i][0]), vz0));
                            acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(_mm256_set1_epi32(w1[i][1]), vz1));
                            acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(_mm256_set1_epi32(w1[i][2]), vz2));
                            acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(_mm256_set1_epi32(w1[i][3]), vz3));
                            vh[i] = _mm256_max_epi32(v_zero, _mm256_srai_epi32(acc, 6));
                        }

                        const __m256i v_gmul = _mm256_load_si256(reinterpret_cast<const __m256i*>(gmul_arr));
                        auto eval_ch = [&](int c, __m256i v_mean, __m256i v_half, __m256i v_ax) -> __m256i {
                            __m256i acc = _mm256_set1_epi32(hdr.b2[c]);
                            for (int i = 0; i < 8; ++i) {
                                acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(_mm256_set1_epi32(w2[c][i]), vh[i]));
                            }
                            const __m256i rq6 = _mm256_srai_epi32(acc, 6);
                            const __m256i base_v = _mm256_add_epi32(v_mean, _mm256_srai_epi32(_mm256_mullo_epi32(rq6, v_half), 6));
                            const __m256i delta  = _mm256_srai_epi32(_mm256_mullo_epi32(v_ax, v_gmul), 8);
                            return _mm256_min_epi32(v_255, _mm256_max_epi32(v_zero, _mm256_add_epi32(base_v, delta)));
                        };

                        const __m256i r_out = eval_ch(0, v_mean0, v_half0, v_ax0);
                        const __m256i g_out = eval_ch(1, v_mean1, v_half1, v_ax1);
                        const __m256i b_out = eval_ch(2, v_mean2, v_half2, v_ax2);
                        const __m256i a_out = eval_ch(3, v_mean3, v_half3, v_ax3);

                        const __m256i packed = _mm256_or_si256(
                            _mm256_or_si256(r_out, _mm256_slli_epi32(g_out, 8)),
                            _mm256_or_si256(_mm256_slli_epi32(b_out, 16), _mm256_slli_epi32(a_out, 24)));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out_row + static_cast<std::size_t>(xb) * 4u), packed);
                    }
                }
            }

            // Scalar tail (or non-AVX2 fallback)
            for (; x < hdr.width; ++x) {
                const uint32_t tx = std::min(x / 16u, hdr.tile_cols - 1u);
                const auto& meta = row_tiles[tx];
                const int32_t px_q2 = static_cast<int32_t>(x) * 64 + 32 - 128;
                const int32_t x0 = std::clamp<int32_t>(px_q2 >= 0 ? (px_q2 >> 8) : 0, 0, static_cast<int32_t>(hdr.latent_w) - 1);
                const int32_t x1 = std::min<int32_t>(x0 + 1, static_cast<int32_t>(hdr.latent_w) - 1);
                const int32_t wx = std::clamp<int32_t>(px_q2 - (x0 << 8), 0, 256);
                const int32_t inv_wx = 256 - wx;

                const uint32_t p00 = lat_row0[x0], p10 = lat_row0[x1];
                const uint32_t p01 = lat_row1[x0], p11 = lat_row1[x1];
                int32_t z_q8[4]{};
                for (int c = 0; c < 4; ++c) {
                    const int32_t v00 = static_cast<int8_t>((p00 >> (c * 8)) & 0xFFu);
                    const int32_t v10 = static_cast<int8_t>((p10 >> (c * 8)) & 0xFFu);
                    const int32_t v01 = static_cast<int8_t>((p01 >> (c * 8)) & 0xFFu);
                    const int32_t v11 = static_cast<int8_t>((p11 >> (c * 8)) & 0xFFu);
                    z_q8[c] = ((v00 * inv_wx + v10 * wx) * inv_wy + (v01 * inv_wx + v11 * wx) * wy) >> 16;
                }
                int32_t r_q6[4]{};
                EvalMlpPixel(hdr, z_q8, r_q6);

                const uint32_t lx = std::min(x / 4u, hdr.latent_w - 1u);
                const uint32_t b_idx = gain_row_base + lx;
                const uint32_t gain_step = (gains[b_idx / 4u] >> ((b_idx & 3u) * 8u)) & 0xFFu;
                const uint32_t lin = lin_row_base + x;
                const uint32_t q2 = (residuals[lin / 16u] >> ((lin & 15u) * 2u)) & 3u;
                uint8_t* out = out_row + static_cast<std::size_t>(x) * 4u;
                for (int c = 0; c < 4; ++c) {
                    const int32_t base_v = static_cast<int32_t>(meta.mean_rgba[c]) +
                        ((r_q6[c] * static_cast<int32_t>(meta.half_range[c])) >> 6);
                    const int32_t res_delta = (static_cast<int32_t>(meta.detail_axis[c]) *
                        static_cast<int32_t>(gain_step) * kResMul2[q2]) >> 8;
                    out[c] = ClampByte(base_v + res_delta);
                }
            }
        }
    };

    const uint32_t rows_per_chunk = (hdr.height >= 1024u) ? 64u : 32u;
    CpuParallelFor(hdr.height, rows_per_chunk, 10u, decode_rows);
    return true;
}

} // namespace vstc
