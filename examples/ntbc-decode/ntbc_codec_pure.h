#ifndef NTBC_CODEC_PURE_H
#define NTBC_CODEC_PURE_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NTBC_NUM_LEVELS 4u
#define NTBC_IN_DIM     48u  // 8 + 16 + 16 + 8 multi-resolution bilinear latent channels
#define NTBC_HIDDEN_DIM 64u  // 3 hidden layers x 64 neurons (16x16 WMMA aligned)
#define NTBC_OUT_DIM    16u  // 9 active PBR channels (Albedo3 + Normal3 + ORM3) + 7 pad
#define NTBC_PBR_CH     9u

static const uint32_t kNtbcLevelCh[NTBC_NUM_LEVELS] = { 8u, 16u, 16u, 8u };
static const uint32_t kNtbcLevelDiv[NTBC_NUM_LEVELS] = { 4u, 8u, 16u, 32u }; // 4.0 + 2.0 + 0.5 + 0.0625 = 6.5625 bpp in FP8

// OCP FP8 E4M3fn: 1 sign, 4 exp (bias 7), 3 mantissa; max finite = 448.0, 0x7f/0xff = NaN.
static inline uint8_t ntbc_f32_to_fp8_e4m3(float x) {
    if (isnan(x)) return 0x7fu;
    uint32_t sign = (x < 0.0f) ? 0x80u : 0x00u;
    float a = fabsf(x);
    if (a >= 448.0f) return (uint8_t)(sign | 0x7eu); // saturate to max finite 448.0
    if (a < 0.0009765625f) return (uint8_t)sign;     // < 2^-10 rounds to 0

    if (a < 0.015625f) { // subnormal (< 2^-6): value = mant * 2^-9
        uint32_t m = (uint32_t)lroundf(a * 512.0f);
        if (m >= 8u) return (uint8_t)(sign | 0x08u); // promoted to smallest normal
        return (uint8_t)(sign | (m & 0x7u));
    }
    int e = 0;
    float frac = frexpf(a, &e); // a = frac * 2^e, frac in [0.5, 1.0)
    int exp_unbiased = e - 1;
    int exp_biased = exp_unbiased + 7;
    float mant_f = (frac * 2.0f - 1.0f) * 8.0f;
    uint32_t m = (uint32_t)lroundf(mant_f);
    if (m >= 8u) {
        m = 0u;
        exp_biased++;
    }
    if (exp_biased > 15 || (exp_biased == 15 && m >= 7u)) {
        return (uint8_t)(sign | 0x7eu);
    }
    return (uint8_t)(sign | ((uint32_t)exp_biased << 3) | (m & 0x7u));
}

static inline float ntbc_fp8_e4m3_to_f32(uint8_t b) {
    float sign = (b & 0x80u) ? -1.0f : 1.0f;
    uint32_t exp = (b >> 3) & 0xfu;
    uint32_t mant = b & 0x7u;
    if (exp == 15u && mant == 7u) return NAN;
    if (exp == 0u) return sign * ((float)mant * (1.0f / 512.0f));
    float val = ldexpf(1.0f + (float)mant * 0.125f, (int)exp - 7);
    return sign * val;
}

static inline uint16_t ntbc_f32_to_f16(float value) {
    uint32_t bits = 0u;
    memcpy(&bits, &value, sizeof(bits));
    uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = (int32_t)((bits >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = bits & 0x7fffffu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x800000u) >> (1 - exp);
        return (uint16_t)(sign | ((mant + 0x1000u) >> 13));
    }
    if (exp >= 31) return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | ((mant + 0x1000u) >> 13));
}

static inline float ntbc_f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) bits = sign;
        else {
            exp = 1u;
            while ((mant & 0x400u) == 0u) { mant <<= 1; exp--; }
            mant &= 0x3ffu;
            bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static inline float ntbc_clamp01(float x) {
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

static inline float ntbc_selu(float x) {
    return (x > 0.0f) ? (1.050700987f * x) : (1.758099341f * (expf(x) - 1.0f));
}

static inline float ntbc_selu_deriv(float x) {
    return (x > 0.0f) ? 1.050700987f : (1.758099341f * expf(x));
}

static inline float ntbc_sigmoid(float x) {
    if (x >= 0.0f) {
        float z = expf(-x);
        return 1.0f / (1.0f + z);
    } else {
        float z = expf(x);
        return z / (1.0f + z);
    }
}

// Compact 3x64 MLP weights: 48->64->64->64->16 (~12.5 KiB in FP8, ~25 KiB in FP16).
typedef struct {
    float w0[NTBC_IN_DIM * NTBC_HIDDEN_DIM];     // [48, 64]
    float b0[NTBC_HIDDEN_DIM];
    float w1[NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM]; // [64, 64]
    float b1[NTBC_HIDDEN_DIM];
    float w2[NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM]; // [64, 64]
    float b2[NTBC_HIDDEN_DIM];
    float w3[NTBC_HIDDEN_DIM * NTBC_OUT_DIM];    // [64, 16]
    float b3[NTBC_OUT_DIM];
} NTBCWeightsF32;

typedef struct {
    uint8_t  w0[NTBC_IN_DIM * NTBC_HIDDEN_DIM];
    uint8_t  w1[NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM];
    uint8_t  w2[NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM];
    uint8_t  w3[NTBC_HIDDEN_DIM * NTBC_OUT_DIM];
    uint16_t b0[NTBC_HIDDEN_DIM];
    uint16_t b1[NTBC_HIDDEN_DIM];
    uint16_t b2[NTBC_HIDDEN_DIM];
    uint16_t b3[NTBC_OUT_DIM];
} NTBCWeightsFP8;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t lw[NTBC_NUM_LEVELS];
    uint32_t lh[NTBC_NUM_LEVELS];
    uint8_t *latents_fp8[NTBC_NUM_LEVELS]; // [lh * lw * kNtbcLevelCh[l]]
    float   *latents_f32[NTBC_NUM_LEVELS]; // training master copy (optional/freed after quantize)
    NTBCWeightsF32 w_f32;
    NTBCWeightsFP8 w_fp8;
} NTBCAsset;

static inline void ntbc_asset_free(NTBCAsset *a) {
    if (!a) return;
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        free(a->latents_fp8[l]);
        free(a->latents_f32[l]);
    }
    memset(a, 0, sizeof(*a));
}

static inline size_t ntbc_asset_payload_bytes(const NTBCAsset *a) {
    size_t bytes = sizeof(NTBCWeightsFP8);
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l)
        bytes += (size_t)a->lw[l] * (size_t)a->lh[l] * (size_t)kNtbcLevelCh[l];
    return bytes;
}

static inline double ntbc_asset_bpp(const NTBCAsset *a) {
    if (!a || a->width == 0u || a->height == 0u) return 0.0;
    return (double)ntbc_asset_payload_bytes(a) * 8.0 / ((double)a->width * (double)a->height);
}

static inline bool ntbc_asset_alloc(NTBCAsset *a, uint32_t width, uint32_t height) {
    memset(a, 0, sizeof(*a));
    if (width < 4u || height < 4u) return false;
    a->width = width;
    a->height = height;
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        uint32_t d = kNtbcLevelDiv[l];
        a->lw[l] = (width + d - 1u) / d;
        a->lh[l] = (height + d - 1u) / d;
        if (a->lw[l] < 2u) a->lw[l] = 2u;
        if (a->lh[l] < 2u) a->lh[l] = 2u;
        size_t n = (size_t)a->lw[l] * (size_t)a->lh[l] * (size_t)kNtbcLevelCh[l];
        a->latents_fp8[l] = (uint8_t *)calloc(n, sizeof(uint8_t));
        a->latents_f32[l] = (float *)calloc(n, sizeof(float));
        if (!a->latents_fp8[l] || !a->latents_f32[l]) {
            ntbc_asset_free(a);
            return false;
        }
    }
    return true;
}

static inline void ntbc_quantize_asset_fp8(NTBCAsset *a) {
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        size_t n = (size_t)a->lw[l] * (size_t)a->lh[l] * (size_t)kNtbcLevelCh[l];
        for (size_t i = 0u; i < n; ++i)
            a->latents_fp8[l][i] = ntbc_f32_to_fp8_e4m3(a->latents_f32[l][i]);
    }
    for (size_t i = 0u; i < NTBC_IN_DIM * NTBC_HIDDEN_DIM; ++i) a->w_fp8.w0[i] = ntbc_f32_to_fp8_e4m3(a->w_f32.w0[i]);
    for (size_t i = 0u; i < NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM; ++i) a->w_fp8.w1[i] = ntbc_f32_to_fp8_e4m3(a->w_f32.w1[i]);
    for (size_t i = 0u; i < NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM; ++i) a->w_fp8.w2[i] = ntbc_f32_to_fp8_e4m3(a->w_f32.w2[i]);
    for (size_t i = 0u; i < NTBC_HIDDEN_DIM * NTBC_OUT_DIM; ++i) a->w_fp8.w3[i] = ntbc_f32_to_fp8_e4m3(a->w_f32.w3[i]);
    for (size_t i = 0u; i < NTBC_HIDDEN_DIM; ++i) {
        a->w_fp8.b0[i] = ntbc_f32_to_f16(a->w_f32.b0[i]);
        a->w_fp8.b1[i] = ntbc_f32_to_f16(a->w_f32.b1[i]);
        a->w_fp8.b2[i] = ntbc_f32_to_f16(a->w_f32.b2[i]);
    }
    for (size_t i = 0u; i < NTBC_OUT_DIM; ++i) a->w_fp8.b3[i] = ntbc_f32_to_f16(a->w_f32.b3[i]);
}

// Bilinear latent sampling from the quantized FP8 pyramid into 48-element input feature vector.
static inline void ntbc_sample_latents_fp8(const NTBCAsset *a, float u, float v, float feat[NTBC_IN_DIM]) {
    uint32_t out_off = 0u;
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        uint32_t ch = kNtbcLevelCh[l];
        uint32_t lw = a->lw[l], lh = a->lh[l];
        float fx = ntbc_clamp01(u) * (float)(lw - 1u);
        float fy = ntbc_clamp01(v) * (float)(lh - 1u);
        uint32_t x0 = (uint32_t)fx;
        uint32_t y0 = (uint32_t)fy;
        uint32_t x1 = (x0 + 1u < lw) ? (x0 + 1u) : (lw - 1u);
        uint32_t y1 = (y0 + 1u < lh) ? (y0 + 1u) : (lh - 1u);
        float tx = fx - (float)x0;
        float ty = fy - (float)y0;
        float w00 = (1.0f - tx) * (1.0f - ty);
        float w10 = tx * (1.0f - ty);
        float w01 = (1.0f - tx) * ty;
        float w11 = tx * ty;
        const uint8_t *g = a->latents_fp8[l];
        const uint8_t *p00 = &g[((size_t)y0 * lw + x0) * ch];
        const uint8_t *p10 = &g[((size_t)y0 * lw + x1) * ch];
        const uint8_t *p01 = &g[((size_t)y1 * lw + x0) * ch];
        const uint8_t *p11 = &g[((size_t)y1 * lw + x1) * ch];
        for (uint32_t c = 0u; c < ch; ++c) {
            feat[out_off + c] = w00 * ntbc_fp8_e4m3_to_f32(p00[c]) +
                                w10 * ntbc_fp8_e4m3_to_f32(p10[c]) +
                                w01 * ntbc_fp8_e4m3_to_f32(p01[c]) +
                                w11 * ntbc_fp8_e4m3_to_f32(p11[c]);
        }
        out_off += ch;
    }
}

static inline void ntbc_mlp_forward_fp8(const NTBCWeightsFP8 *w, const float in[NTBC_IN_DIM],
                                        float out[NTBC_OUT_DIM]) {
    float h0[NTBC_HIDDEN_DIM], h1[NTBC_HIDDEN_DIM], h2[NTBC_HIDDEN_DIM];
    for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
        float acc = ntbc_f16_to_f32(w->b0[j]);
        for (uint32_t i = 0u; i < NTBC_IN_DIM; ++i)
            acc += in[i] * ntbc_fp8_e4m3_to_f32(w->w0[i * NTBC_HIDDEN_DIM + j]);
        h0[j] = ntbc_selu(acc);
    }
    for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
        float acc = ntbc_f16_to_f32(w->b1[j]);
        for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i)
            acc += h0[i] * ntbc_fp8_e4m3_to_f32(w->w1[i * NTBC_HIDDEN_DIM + j]);
        h1[j] = ntbc_selu(acc);
    }
    for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
        float acc = ntbc_f16_to_f32(w->b2[j]);
        for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i)
            acc += h1[i] * ntbc_fp8_e4m3_to_f32(w->w2[i * NTBC_HIDDEN_DIM + j]);
        h2[j] = ntbc_selu(acc);
    }
    for (uint32_t j = 0u; j < NTBC_OUT_DIM; ++j) {
        float acc = ntbc_f16_to_f32(w->b3[j]);
        for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i)
            acc += h2[i] * ntbc_fp8_e4m3_to_f32(w->w3[i * NTBC_OUT_DIM + j]);
        out[j] = ntbc_sigmoid(acc);
    }
}

// =========================================================================
// Analytical BC1, BC4, BC5, and BC7-Mode6 Block Projection & Exact Decoders
// =========================================================================

typedef struct { uint32_t w[2]; } NTBCBlock8;   // BC1 / BC4 (8 bytes)
typedef struct { uint32_t w[4]; } NTBCBlock16;  // BC5 / BC7 (16 bytes)

static inline uint16_t ntbc_rgb_to_565(float r, float g, float b) {
    uint32_t ri = (uint32_t)(ntbc_clamp01(r) * 31.0f + 0.5f);
    uint32_t gi = (uint32_t)(ntbc_clamp01(g) * 63.0f + 0.5f);
    uint32_t bi = (uint32_t)(ntbc_clamp01(b) * 31.0f + 0.5f);
    return (uint16_t)((ri << 11) | (gi << 5) | bi);
}

static inline void ntbc_565_to_rgb(uint16_t c, float rgb[3]) {
    uint32_t r = (c >> 11) & 31u;
    uint32_t g = (c >> 5) & 63u;
    uint32_t b = c & 31u;
    rgb[0] = (float)((r << 3) | (r >> 2)) * (1.0f / 255.0f);
    rgb[1] = (float)((g << 2) | (g >> 4)) * (1.0f / 255.0f);
    rgb[2] = (float)((b << 3) | (b >> 2)) * (1.0f / 255.0f);
}

// Computes covariance-aligned principal endpoints e0, e1 for a 16-texel block with C channels (3 or 4).
static inline void ntbc_principal_endpoints(const float *texels, int ch, float *e0, float *e1) {
    float mu[4] = { 0, 0, 0, 0 }, mn[4], mx[4];
    for (int c = 0; c < ch; ++c) mn[c] = mx[c] = texels[c];
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < ch; ++c) {
            float v = texels[i * ch + c];
            mu[c] += v;
            if (v < mn[c]) mn[c] = v;
            if (v > mx[c]) mx[c] = v;
        }
    }
    int dom = 0;
    float dom_span = -1.0f;
    for (int c = 0; c < ch; ++c) {
        mu[c] *= (1.0f / 16.0f);
        if (mx[c] - mn[c] > dom_span) { dom_span = mx[c] - mn[c]; dom = c; }
    }
    float dir[4] = { 0, 0, 0, 0 };
    for (int c = 0; c < ch; ++c) {
        float cov = 0.0f;
        for (int i = 0; i < 16; ++i)
            cov += (texels[i * ch + c] - mu[c]) * (texels[i * ch + dom] - mu[dom]);
        dir[c] = (cov < 0.0f) ? -(mx[c] - mn[c]) : (mx[c] - mn[c]);
    }
    // 2 power iterations on 16-texel covariance for accurate principal axis.
    for (int it = 0; it < 2; ++it) {
        float ndir[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < 16; ++i) {
            float proj = 0.0f;
            for (int c = 0; c < ch; ++c) proj += (texels[i * ch + c] - mu[c]) * dir[c];
            for (int c = 0; c < ch; ++c) ndir[c] += proj * (texels[i * ch + c] - mu[c]);
        }
        float l2 = 0.0f;
        for (int c = 0; c < ch; ++c) l2 += ndir[c] * ndir[c];
        if (l2 > 1e-12f) {
            float inv = 1.0f / sqrtf(l2);
            for (int c = 0; c < ch; ++c) dir[c] = ndir[c] * inv;
        }
    }
    float l2 = 0.0f;
    for (int c = 0; c < ch; ++c) l2 += dir[c] * dir[c];
    if (l2 < 1e-12f) {
        for (int c = 0; c < ch; ++c) { e0[c] = ntbc_clamp01(mn[c]); e1[c] = ntbc_clamp01(mx[c]); }
        return;
    }
    float inv = 1.0f / sqrtf(l2);
    for (int c = 0; c < ch; ++c) dir[c] *= inv;
    float tmin = 1e30f, tmax = -1e30f;
    for (int i = 0; i < 16; ++i) {
        float t = 0.0f;
        for (int c = 0; c < ch; ++c) t += (texels[i * ch + c] - mu[c]) * dir[c];
        if (t < tmin) tmin = t;
        if (t > tmax) tmax = t;
    }
    for (int c = 0; c < ch; ++c) {
        e0[c] = ntbc_clamp01(mu[c] + tmin * dir[c]);
        e1[c] = ntbc_clamp01(mu[c] + tmax * dir[c]);
    }
}

static inline NTBCBlock8 ntbc_encode_bc1_block(const float texels[16][3]) {
    float ep0[3], ep1[3];
    ntbc_principal_endpoints(&texels[0][0], 3, ep0, ep1);
    uint16_t c0 = ntbc_rgb_to_565(ep1[0], ep1[1], ep1[2]);
    uint16_t c1 = ntbc_rgb_to_565(ep0[0], ep0[1], ep0[2]);
    if (c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }
    if (c0 == c1) {
        if (c0 < 0xffffu) c0++;
        else c1--;
    }

    float p[4][3];
    ntbc_565_to_rgb(c0, p[0]);
    ntbc_565_to_rgb(c1, p[1]);
    for (int c = 0; c < 3; ++c) {
        p[2][c] = (2.0f * p[0][c] + p[1][c]) * (1.0f / 3.0f);
        p[3][c] = (p[0][c] + 2.0f * p[1][c]) * (1.0f / 3.0f);
    }

    uint32_t indices = 0u;
    for (int i = 0; i < 16; ++i) {
        int best = 0;
        float best_d = 1e30f;
        for (int k = 0; k < 4; ++k) {
            float dr = texels[i][0] - p[k][0];
            float dg = texels[i][1] - p[k][1];
            float db = texels[i][2] - p[k][2];
            float d = dr * dr + dg * dg + db * db;
            if (d < best_d) { best_d = d; best = k; }
        }
        indices |= ((uint32_t)best << (2 * i));
    }
    NTBCBlock8 out = { { (uint32_t)c0 | ((uint32_t)c1 << 16), indices } };
    return out;
}

static inline void ntbc_decode_bc1_block(NTBCBlock8 blk, float texels[16][3]) {
    uint16_t c0 = (uint16_t)(blk.w[0] & 0xffffu);
    uint16_t c1 = (uint16_t)(blk.w[0] >> 16);
    float p[4][3];
    ntbc_565_to_rgb(c0, p[0]);
    ntbc_565_to_rgb(c1, p[1]);
    if (c0 > c1) {
        for (int c = 0; c < 3; ++c) {
            p[2][c] = (2.0f * p[0][c] + p[1][c]) * (1.0f / 3.0f);
            p[3][c] = (p[0][c] + 2.0f * p[1][c]) * (1.0f / 3.0f);
        }
    } else {
        for (int c = 0; c < 3; ++c) {
            p[2][c] = 0.5f * (p[0][c] + p[1][c]);
            p[3][c] = 0.0f;
        }
    }
    for (int i = 0; i < 16; ++i) {
        uint32_t idx = (blk.w[1] >> (2 * i)) & 3u;
        texels[i][0] = p[idx][0];
        texels[i][1] = p[idx][1];
        texels[i][2] = p[idx][2];
    }
}

static inline NTBCBlock8 ntbc_encode_bc4_block(const float texels[16]) {
    float mn = texels[0], mx = texels[0];
    for (int i = 1; i < 16; ++i) {
        if (texels[i] < mn) mn = texels[i];
        if (texels[i] > mx) mx = texels[i];
    }
    uint8_t e0 = (uint8_t)(ntbc_clamp01(mx) * 255.0f + 0.5f);
    uint8_t e1 = (uint8_t)(ntbc_clamp01(mn) * 255.0f + 0.5f);
    if (e0 <= e1) {
        if (e0 < 255u) e0 = (uint8_t)(e1 + 1u);
        else e1 = (uint8_t)(e0 - 1u);
    }
    float f0 = (float)e0 * (1.0f / 255.0f);
    float f1 = (float)e1 * (1.0f / 255.0f);
    float inv_span = (f0 > f1) ? (7.0f / (f0 - f1)) : 0.0f;

    // BC4 8-value mode (e0 > e1): code 0=e0, 1=e1, 2=(6e0+1e1)/7 .. 7=(1e0+6e1)/7
    uint64_t idx_bits = 0u;
    for (int i = 0; i < 16; ++i) {
        float t = (f0 - ntbc_clamp01(texels[i])) * inv_span;
        int q = (int)lroundf(t);
        if (q < 0) q = 0;
        if (q > 7) q = 7;
        uint32_t code = (q == 0) ? 0u : (q == 7 ? 1u : (uint32_t)(q + 1));
        idx_bits |= ((uint64_t)code << (3 * i));
    }
    uint64_t packed = (uint64_t)e0 | ((uint64_t)e1 << 8) | (idx_bits << 16);
    NTBCBlock8 out = { { (uint32_t)(packed & 0xffffffffu), (uint32_t)(packed >> 32) } };
    return out;
}

static inline void ntbc_decode_bc4_block(NTBCBlock8 blk, float texels[16]) {
    uint64_t packed = (uint64_t)blk.w[0] | ((uint64_t)blk.w[1] << 32);
    uint8_t e0 = (uint8_t)(packed & 0xffu);
    uint8_t e1 = (uint8_t)((packed >> 8) & 0xffu);
    float pal[8];
    pal[0] = (float)e0 * (1.0f / 255.0f);
    pal[1] = (float)e1 * (1.0f / 255.0f);
    if (e0 > e1) {
        for (int k = 1; k <= 6; ++k)
            pal[k + 1] = ((float)(7 - k) * pal[0] + (float)k * pal[1]) * (1.0f / 7.0f);
    } else {
        for (int k = 1; k <= 4; ++k)
            pal[k + 1] = ((float)(5 - k) * pal[0] + (float)k * pal[1]) * (1.0f / 5.0f);
        pal[6] = 0.0f;
        pal[7] = 1.0f;
    }
    uint64_t bits = packed >> 16;
    for (int i = 0; i < 16; ++i) {
        uint32_t code = (uint32_t)((bits >> (3 * i)) & 7u);
        texels[i] = pal[code];
    }
}

static inline NTBCBlock16 ntbc_encode_bc5_block(const float nx[16], const float ny[16]) {
    NTBCBlock8 bx = ntbc_encode_bc4_block(nx);
    NTBCBlock8 by = ntbc_encode_bc4_block(ny);
    NTBCBlock16 out = { { bx.w[0], bx.w[1], by.w[0], by.w[1] } };
    return out;
}

static inline void ntbc_decode_bc5_block(NTBCBlock16 blk, float nx[16], float ny[16]) {
    NTBCBlock8 bx = { { blk.w[0], blk.w[1] } };
    NTBCBlock8 by = { { blk.w[2], blk.w[3] } };
    ntbc_decode_bc4_block(bx, nx);
    ntbc_decode_bc4_block(by, ny);
}

static const uint32_t kBc7Weights4[16] = {
    0u, 4u, 9u, 13u, 17u, 21u, 26u, 30u, 34u, 38u, 43u, 47u, 51u, 55u, 60u, 64u
};

static inline void ntbc_bc7_write_bits(uint32_t w[4], uint32_t bit_pos, uint32_t width, uint32_t val) {
    uint32_t idx = bit_pos >> 5;
    uint32_t sh = bit_pos & 31u;
    uint32_t mask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    val &= mask;
    w[idx] |= (val << sh);
    if (sh + width > 32u) w[idx + 1u] |= (val >> (32u - sh));
}

static inline uint32_t ntbc_bc7_read_bits(const uint32_t w[4], uint32_t bit_pos, uint32_t width) {
    uint32_t idx = bit_pos >> 5;
    uint32_t sh = bit_pos & 31u;
    uint32_t mask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    uint32_t lo = w[idx] >> sh;
    if (sh + width <= 32u) return lo & mask;
    return (lo | (w[idx + 1u] << (32u - sh))) & mask;
}

// Analytical BC7 Mode 6 encoder (1 subset, RGBA 7777 + 2 shared p-bits, 4-bit indices).
static inline NTBCBlock16 ntbc_encode_bc7_mode6(const float texels[16][4]) {
    float ep0[4], ep1[4];
    ntbc_principal_endpoints(&texels[0][0], 4, ep0, ep1);
    uint8_t e0[4], e1[4];
    for (int c = 0; c < 4; ++c) {
        e0[c] = (uint8_t)(ntbc_clamp01(ep0[c]) * 255.0f + 0.5f);
        e1[c] = (uint8_t)(ntbc_clamp01(ep1[c]) * 255.0f + 0.5f);
    }
    uint32_t p0 = ((e0[0] & 1u) + (e0[1] & 1u) + (e0[2] & 1u) + (e0[3] & 1u)) >= 2u ? 1u : 0u;
    uint32_t p1 = ((e1[0] & 1u) + (e1[1] & 1u) + (e1[2] & 1u) + (e1[3] & 1u)) >= 2u ? 1u : 0u;
    uint8_t q0[4], q1[4];
    for (int c = 0; c < 4; ++c) {
        q0[c] = (uint8_t)(((e0[c] >> 1) << 1) | p0);
        q1[c] = (uint8_t)(((e1[c] >> 1) << 1) | p1);
    }

    float axis[4];
    float len2 = 0.0f;
    for (int c = 0; c < 4; ++c) {
        axis[c] = (float)((int)q1[c] - (int)q0[c]);
        len2 += axis[c] * axis[c];
    }
    uint8_t idx[16];
    for (int i = 0; i < 16; ++i) {
        if (len2 < 1e-4f) {
            idx[i] = 0u;
        } else {
            float dot = 0.0f;
            for (int c = 0; c < 4; ++c)
                dot += (ntbc_clamp01(texels[i][c]) * 255.0f - (float)q0[c]) * axis[c];
            float t = dot / len2;
            int q = (int)lroundf(ntbc_clamp01(t) * 15.0f);
            idx[i] = (uint8_t)(q < 0 ? 0 : (q > 15 ? 15 : q));
        }
    }
    // BC7 Mode 6 anchor constraint: texel 0 MSB must be 0 (idx[0] < 8).
    if (idx[0] >= 8u) {
        for (int c = 0; c < 4; ++c) { uint8_t t = q0[c]; q0[c] = q1[c]; q1[c] = t; }
        uint32_t tp = p0; p0 = p1; p1 = tp;
        for (int i = 0; i < 16; ++i) idx[i] = (uint8_t)(15u - idx[i]);
    }

    NTBCBlock16 out = { { 0u, 0u, 0u, 0u } };
    ntbc_bc7_write_bits(out.w, 0u, 7u, 0x40u); // Mode 6
    ntbc_bc7_write_bits(out.w, 7u, 7u, q0[0] >> 1);
    ntbc_bc7_write_bits(out.w, 14u, 7u, q1[0] >> 1);
    ntbc_bc7_write_bits(out.w, 21u, 7u, q0[1] >> 1);
    ntbc_bc7_write_bits(out.w, 28u, 7u, q1[1] >> 1);
    ntbc_bc7_write_bits(out.w, 35u, 7u, q0[2] >> 1);
    ntbc_bc7_write_bits(out.w, 42u, 7u, q1[2] >> 1);
    ntbc_bc7_write_bits(out.w, 49u, 7u, q0[3] >> 1);
    ntbc_bc7_write_bits(out.w, 56u, 7u, q1[3] >> 1);
    ntbc_bc7_write_bits(out.w, 63u, 1u, p0);
    ntbc_bc7_write_bits(out.w, 64u, 1u, p1);
    ntbc_bc7_write_bits(out.w, 65u, 3u, idx[0] & 7u);
    for (int i = 1; i < 16; ++i)
        ntbc_bc7_write_bits(out.w, 68u + (uint32_t)(i - 1) * 4u, 4u, idx[i] & 15u);
    return out;
}

static inline bool ntbc_decode_bc7_mode6(NTBCBlock16 blk, float texels[16][4]) {
    if (ntbc_bc7_read_bits(blk.w, 0u, 7u) != 0x40u) return false;
    uint32_t p0 = ntbc_bc7_read_bits(blk.w, 63u, 1u);
    uint32_t p1 = ntbc_bc7_read_bits(blk.w, 64u, 1u);
    uint32_t e0[4], e1[4];
    e0[0] = (ntbc_bc7_read_bits(blk.w, 7u, 7u) << 1) | p0;
    e1[0] = (ntbc_bc7_read_bits(blk.w, 14u, 7u) << 1) | p1;
    e0[1] = (ntbc_bc7_read_bits(blk.w, 21u, 7u) << 1) | p0;
    e1[1] = (ntbc_bc7_read_bits(blk.w, 28u, 7u) << 1) | p1;
    e0[2] = (ntbc_bc7_read_bits(blk.w, 35u, 7u) << 1) | p0;
    e1[2] = (ntbc_bc7_read_bits(blk.w, 42u, 7u) << 1) | p1;
    e0[3] = (ntbc_bc7_read_bits(blk.w, 49u, 7u) << 1) | p0;
    e1[3] = (ntbc_bc7_read_bits(blk.w, 56u, 7u) << 1) | p1;
    for (int i = 0; i < 16; ++i) {
        uint32_t idx = (i == 0) ? ntbc_bc7_read_bits(blk.w, 65u, 3u)
                                : ntbc_bc7_read_bits(blk.w, 68u + (uint32_t)(i - 1) * 4u, 4u);
        uint32_t w = kBc7Weights4[idx];
        for (int c = 0; c < 4; ++c) {
            uint32_t v = ((64u - w) * e0[c] + w * e1[c] + 32u) >> 6;
            texels[i][c] = (float)v * (1.0f / 255.0f);
        }
    }
    return true;
}

// =========================================================================
// Procedural 9-Channel PBR Material Generator & Lightweight Online Trainer
// =========================================================================

// Generates deterministic 9-channel PBR material (Albedo RGB + Normal XYZ [0,1] + ORM) for any W x H.
static inline void ntbc_generate_pbr_material(uint32_t w, uint32_t h, float *out_9ch) {
    const float two_pi = 6.28318530717958647692f;
    for (uint32_t y = 0u; y < h; ++y) {
        float v = ((float)y + 0.5f) / (float)h;
        for (uint32_t x = 0u; x < w; ++x) {
            float u = ((float)x + 0.5f) / (float)w;
            // Tiled stonework + metallic inlay pattern with smooth analytical heightfield derivatives.
            float s1 = sinf(two_pi * (4.0f * u + 2.0f * v));
            float c1 = cosf(two_pi * (4.0f * u - 3.0f * v));
            float s2 = sinf(two_pi * (12.0f * u)) * sinf(two_pi * (12.0f * v));
            float mortar = 0.5f + 0.5f * tanhf(4.0f * (fabsf(sinf(two_pi * 4.0f * u)) * fabsf(sinf(two_pi * 4.0f * v)) - 0.12f));
            float metal_band = 0.5f + 0.5f * sinf(two_pi * (2.0f * u + v));

            // Albedo RGB
            float r = ntbc_clamp01(0.22f + 0.48f * mortar + 0.14f * s1 + 0.08f * s2);
            float g = ntbc_clamp01(0.20f + 0.42f * mortar + 0.10f * c1 + 0.12f * metal_band);
            float b = ntbc_clamp01(0.18f + 0.34f * mortar + 0.18f * metal_band - 0.06f * s1);

            // Analytical tangent-space normal
            float dhdu = 0.18f * cosf(two_pi * (4.0f * u + 2.0f * v)) + 0.08f * cosf(two_pi * 12.0f * u) * sinf(two_pi * 12.0f * v);
            float dhdv = 0.14f * sinf(two_pi * (4.0f * u - 3.0f * v)) + 0.08f * sinf(two_pi * 12.0f * u) * cosf(two_pi * 12.0f * v);
            float inv_len = 1.0f / sqrtf(dhdu * dhdu + dhdv * dhdv + 1.0f);
            float nx = -dhdu * inv_len * 0.5f + 0.5f;
            float ny = -dhdv * inv_len * 0.5f + 0.5f;
            float nz = 1.0f * inv_len * 0.5f + 0.5f;

            // ORM: Occlusion, Roughness, Metallic
            float occ = ntbc_clamp01(0.45f + 0.50f * mortar);
            float rough = ntbc_clamp01(0.82f - 0.50f * metal_band + 0.08f * s2);
            float metal = ntbc_clamp01(0.10f + 0.80f * metal_band * mortar);

            float *dst = &out_9ch[((size_t)y * w + x) * NTBC_PBR_CH];
            dst[0] = r;   dst[1] = g;     dst[2] = b;
            dst[3] = nx;  dst[4] = ny;    dst[5] = nz;
            dst[6] = occ; dst[7] = rough; dst[8] = metal;
        }
    }
}

// Synthesizes a 9-channel PBR stack from an imported RGB8 albedo image (derives normal + ORM via Sobel luminance).
static inline void ntbc_pbr_from_rgb8(uint32_t w, uint32_t h, const uint8_t *rgb, float *out_9ch) {
    for (uint32_t y = 0u; y < h; ++y) {
        uint32_t ym = (y > 0u) ? (y - 1u) : 0u;
        uint32_t yp = (y + 1u < h) ? (y + 1u) : (h - 1u);
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t xm = (x > 0u) ? (x - 1u) : 0u;
            uint32_t xp = (x + 1u < w) ? (x + 1u) : (w - 1u);
            const uint8_t *p = &rgb[((size_t)y * w + x) * 3u];
            float r = (float)p[0] * (1.0f / 255.0f);
            float g = (float)p[1] * (1.0f / 255.0f);
            float b = (float)p[2] * (1.0f / 255.0f);
            float lum = 0.299f * r + 0.587f * g + 0.114f * b;

            const uint8_t *pl = &rgb[((size_t)y * w + xm) * 3u];
            const uint8_t *pr = &rgb[((size_t)y * w + xp) * 3u];
            const uint8_t *pu = &rgb[((size_t)ym * w + x) * 3u];
            const uint8_t *pd = &rgb[((size_t)yp * w + x) * 3u];
            float ll = (0.299f * pl[0] + 0.587f * pl[1] + 0.114f * pl[2]) * (1.0f / 255.0f);
            float lr = (0.299f * pr[0] + 0.587f * pr[1] + 0.114f * pr[2]) * (1.0f / 255.0f);
            float lu = (0.299f * pu[0] + 0.587f * pu[1] + 0.114f * pu[2]) * (1.0f / 255.0f);
            float ld = (0.299f * pd[0] + 0.587f * pd[1] + 0.114f * pd[2]) * (1.0f / 255.0f);
            float dx = (lr - ll) * 1.5f, dy = (ld - lu) * 1.5f;
            float inv = 1.0f / sqrtf(dx * dx + dy * dy + 1.0f);

            float *dst = &out_9ch[((size_t)y * w + x) * NTBC_PBR_CH];
            dst[0] = r; dst[1] = g; dst[2] = b;
            dst[3] = -dx * inv * 0.5f + 0.5f;
            dst[4] = -dy * inv * 0.5f + 0.5f;
            dst[5] = inv * 0.5f + 0.5f;
            dst[6] = ntbc_clamp01(0.35f + 0.65f * lum);
            dst[7] = ntbc_clamp01(0.85f - 0.55f * lum);
            dst[8] = ntbc_clamp01(fabsf(r - b) * 1.2f);
        }
    }
}

// Fast deterministic training: initializes level 0/1/2/3 latents from downsampled material statistics
// and runs stochastic gradient steps jointly refining latents + 3x64 MLP weights, then quantizes to FP8 E4M3.
static inline void ntbc_train_material(NTBCAsset *a, const float *target_9ch,
                                       uint32_t steps, uint32_t batch_size, float lr) {
    uint64_t rng = UINT64_C(0x517cc1b727220a95);
    // Xavier init + small residual skip diagonal on first 9 PBR channels for fast convergence.
    const float s0 = sqrtf(1.0f / (float)NTBC_IN_DIM) * 0.5f;
    const float sh = sqrtf(1.0f / (float)NTBC_HIDDEN_DIM) * 0.5f;
    for (size_t i = 0u; i < NTBC_IN_DIM * NTBC_HIDDEN_DIM; ++i) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        a->w_f32.w0[i] = ((float)((rng >> 40) & 0xffffu) / 32768.0f - 1.0f) * s0;
    }
    for (size_t i = 0u; i < NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM; ++i) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        a->w_f32.w1[i] = ((float)((rng >> 40) & 0xffffu) / 32768.0f - 1.0f) * sh;
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        a->w_f32.w2[i] = ((float)((rng >> 40) & 0xffffu) / 32768.0f - 1.0f) * sh;
    }
    for (size_t i = 0u; i < NTBC_HIDDEN_DIM * NTBC_OUT_DIM; ++i) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        a->w_f32.w3[i] = ((float)((rng >> 40) & 0xffffu) / 32768.0f - 1.0f) * sh;
    }
    for (uint32_t c = 0u; c < NTBC_PBR_CH; ++c) {
        if (c < 8u) a->w_f32.w0[c * NTBC_HIDDEN_DIM + c] += 0.65f;
        a->w_f32.w0[(8u + c) * NTBC_HIDDEN_DIM + c] += 0.45f;
        a->w_f32.w1[c * NTBC_HIDDEN_DIM + c] += 0.85f;
        a->w_f32.w2[c * NTBC_HIDDEN_DIM + c] += 0.85f;
        a->w_f32.w3[c * NTBC_OUT_DIM + c] += 1.40f;
    }
    memset(a->w_f32.b0, 0, sizeof(a->w_f32.b0));
    memset(a->w_f32.b1, 0, sizeof(a->w_f32.b1));
    memset(a->w_f32.b2, 0, sizeof(a->w_f32.b2));
    memset(a->w_f32.b3, 0, sizeof(a->w_f32.b3));

    // Warm-start pyramid latents aligned identically with bilinear coordinate mapping [0 .. lw-1].
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        uint32_t lw = a->lw[l], lh = a->lh[l], ch = kNtbcLevelCh[l];
        for (uint32_t gy = 0u; gy < lh; ++gy) {
            uint32_t sy = (lh > 1u) ? (uint32_t)((uint64_t)gy * (a->height - 1u) / (lh - 1u)) : 0u;
            for (uint32_t gx = 0u; gx < lw; ++gx) {
                uint32_t sx = (lw > 1u) ? (uint32_t)((uint64_t)gx * (a->width - 1u) / (lw - 1u)) : 0u;
                const float *src = &target_9ch[((size_t)sy * a->width + sx) * NTBC_PBR_CH];
                float *dst = &a->latents_f32[l][((size_t)gy * lw + gx) * ch];
                for (uint32_t c = 0u; c < ch; ++c) {
                    if (c < NTBC_PBR_CH) dst[c] = (src[c] - 0.5f) * 2.0f;
                    else dst[c] = (src[c % NTBC_PBR_CH] - src[(c + 3u) % NTBC_PBR_CH]) * 1.5f;
                }
            }
        }
    }

    // Mini-batch SGD with momentum on weights + direct latent updates.
    NTBCWeightsF32 *grad = (NTBCWeightsF32 *)calloc(1, sizeof(NTBCWeightsF32));
    NTBCWeightsF32 *mom = (NTBCWeightsF32 *)calloc(1, sizeof(NTBCWeightsF32));
    if (!grad || !mom) { free(grad); free(mom); ntbc_quantize_asset_fp8(a); return; }

    const float inv_b = 1.0f / (float)(batch_size > 0u ? batch_size : 1u);
    for (uint32_t step = 0u; step < steps; ++step) {
        memset(grad, 0, sizeof(*grad));
        float cur_lr = lr * (1.0f - 0.6f * ((float)step / (float)(steps + 1u)));
        for (uint32_t b = 0u; b < batch_size; ++b) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            uint32_t px = (uint32_t)(rng % a->width);
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            uint32_t py = (uint32_t)(rng % a->height);
            float u = ((float)px + 0.5f) / (float)a->width;
            float v = ((float)py + 0.5f) / (float)a->height;
            const float *tgt = &target_9ch[((size_t)py * a->width + px) * NTBC_PBR_CH];

            // Forward latent sample (f32 master)
            float feat[NTBC_IN_DIM];
            uint32_t off = 0u;
            for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
                uint32_t ch = kNtbcLevelCh[l], lw = a->lw[l], lh = a->lh[l];
                float fx = ntbc_clamp01(u) * (float)(lw - 1u);
                float fy = ntbc_clamp01(v) * (float)(lh - 1u);
                uint32_t x0 = (uint32_t)fx, y0 = (uint32_t)fy;
                uint32_t x1 = (x0 + 1u < lw) ? (x0 + 1u) : (lw - 1u);
                uint32_t y1 = (y0 + 1u < lh) ? (y0 + 1u) : (lh - 1u);
                float tx = fx - (float)x0, ty = fy - (float)y0;
                float w00 = (1.0f - tx) * (1.0f - ty), w10 = tx * (1.0f - ty);
                float w01 = (1.0f - tx) * ty,          w11 = tx * ty;
                const float *g = a->latents_f32[l];
                const float *p00 = &g[((size_t)y0 * lw + x0) * ch];
                const float *p10 = &g[((size_t)y0 * lw + x1) * ch];
                const float *p01 = &g[((size_t)y1 * lw + x0) * ch];
                const float *p11 = &g[((size_t)y1 * lw + x1) * ch];
                for (uint32_t c = 0u; c < ch; ++c)
                    feat[off + c] = w00 * p00[c] + w10 * p10[c] + w01 * p01[c] + w11 * p11[c];
                off += ch;
            }

            // Forward 3x64 MLP
            float z0[NTBC_HIDDEN_DIM], h0[NTBC_HIDDEN_DIM];
            float z1[NTBC_HIDDEN_DIM], h1[NTBC_HIDDEN_DIM];
            float z2[NTBC_HIDDEN_DIM], h2[NTBC_HIDDEN_DIM];
            float out[NTBC_OUT_DIM];
            for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
                float s = a->w_f32.b0[j];
                for (uint32_t i = 0u; i < NTBC_IN_DIM; ++i) s += feat[i] * a->w_f32.w0[i * NTBC_HIDDEN_DIM + j];
                z0[j] = s; h0[j] = ntbc_selu(s);
            }
            for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
                float s = a->w_f32.b1[j];
                for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i) s += h0[i] * a->w_f32.w1[i * NTBC_HIDDEN_DIM + j];
                z1[j] = s; h1[j] = ntbc_selu(s);
            }
            for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
                float s = a->w_f32.b2[j];
                for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i) s += h1[i] * a->w_f32.w2[i * NTBC_HIDDEN_DIM + j];
                z2[j] = s; h2[j] = ntbc_selu(s);
            }
            for (uint32_t j = 0u; j < NTBC_OUT_DIM; ++j) {
                float s = a->w_f32.b3[j];
                for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i) s += h2[i] * a->w_f32.w3[i * NTBC_OUT_DIM + j];
                out[j] = ntbc_sigmoid(s);
            }

            // Backprop L2 loss on 9 active PBR channels
            float dz3[NTBC_OUT_DIM];
            memset(dz3, 0, sizeof(dz3));
            for (uint32_t j = 0u; j < NTBC_PBR_CH; ++j) {
                float diff = out[j] - tgt[j];
                dz3[j] = 2.0f * diff * out[j] * (1.0f - out[j]) * inv_b;
                grad->b3[j] += dz3[j];
            }
            float dh2[NTBC_HIDDEN_DIM], dz2[NTBC_HIDDEN_DIM];
            for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i) {
                float acc = 0.0f;
                for (uint32_t j = 0u; j < NTBC_PBR_CH; ++j) {
                    grad->w3[i * NTBC_OUT_DIM + j] += h2[i] * dz3[j];
                    acc += a->w_f32.w3[i * NTBC_OUT_DIM + j] * dz3[j];
                }
                dh2[i] = acc;
                dz2[i] = dh2[i] * ntbc_selu_deriv(z2[i]);
                grad->b2[i] += dz2[i];
            }
            float dh1[NTBC_HIDDEN_DIM], dz1[NTBC_HIDDEN_DIM];
            for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i) {
                float acc = 0.0f;
                for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
                    grad->w2[i * NTBC_HIDDEN_DIM + j] += h1[i] * dz2[j];
                    acc += a->w_f32.w2[i * NTBC_HIDDEN_DIM + j] * dz2[j];
                }
                dh1[i] = acc;
                dz1[i] = dh1[i] * ntbc_selu_deriv(z1[i]);
                grad->b1[i] += dz1[i];
            }
            float dh0[NTBC_HIDDEN_DIM], dz0[NTBC_HIDDEN_DIM];
            for (uint32_t i = 0u; i < NTBC_HIDDEN_DIM; ++i) {
                float acc = 0.0f;
                for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
                    grad->w1[i * NTBC_HIDDEN_DIM + j] += h0[i] * dz1[j];
                    acc += a->w_f32.w1[i * NTBC_HIDDEN_DIM + j] * dz1[j];
                }
                dh0[i] = acc;
                dz0[i] = dh0[i] * ntbc_selu_deriv(z0[i]);
                grad->b0[i] += dz0[i];
            }
            float dfeat[NTBC_IN_DIM];
            for (uint32_t i = 0u; i < NTBC_IN_DIM; ++i) {
                float acc = 0.0f;
                for (uint32_t j = 0u; j < NTBC_HIDDEN_DIM; ++j) {
                    grad->w0[i * NTBC_HIDDEN_DIM + j] += feat[i] * dz0[j];
                    acc += a->w_f32.w0[i * NTBC_HIDDEN_DIM + j] * dz0[j];
                }
                dfeat[i] = acc;
            }
            // Update latents directly via bilinear scatter (scale back up from batch-averaged dz3)
            off = 0u;
            const float lat_lr = cur_lr * (float)(batch_size > 0u ? batch_size : 1u) * 0.25f;
            for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
                uint32_t ch = kNtbcLevelCh[l], lw = a->lw[l], lh = a->lh[l];
                float fx = ntbc_clamp01(u) * (float)(lw - 1u);
                float fy = ntbc_clamp01(v) * (float)(lh - 1u);
                uint32_t x0 = (uint32_t)fx, y0 = (uint32_t)fy;
                uint32_t x1 = (x0 + 1u < lw) ? (x0 + 1u) : (lw - 1u);
                uint32_t y1 = (y0 + 1u < lh) ? (y0 + 1u) : (lh - 1u);
                float tx = fx - (float)x0, ty = fy - (float)y0;
                float w00 = (1.0f - tx) * (1.0f - ty), w10 = tx * (1.0f - ty);
                float w01 = (1.0f - tx) * ty,          w11 = tx * ty;
                float *g = a->latents_f32[l];
                float *p00 = &g[((size_t)y0 * lw + x0) * ch];
                float *p10 = &g[((size_t)y0 * lw + x1) * ch];
                float *p01 = &g[((size_t)y1 * lw + x0) * ch];
                float *p11 = &g[((size_t)y1 * lw + x1) * ch];
                for (uint32_t c = 0u; c < ch; ++c) {
                    float d = dfeat[off + c] * lat_lr;
                    p00[c] -= d * w00; p10[c] -= d * w10;
                    p01[c] -= d * w01; p11[c] -= d * w11;
                }
                off += ch;
            }
        }
        // Momentum SGD step on MLP parameters
        float *wp = (float *)&a->w_f32;
        float *gp = (float *)grad;
        float *mp = (float *)mom;
        const size_t n_params = sizeof(NTBCWeightsF32) / sizeof(float);
        for (size_t i = 0u; i < n_params; ++i) {
            mp[i] = 0.85f * mp[i] + gp[i];
            wp[i] -= cur_lr * mp[i];
        }
    }
    free(grad);
    free(mom);
    ntbc_quantize_asset_fp8(a);
}

// Decodes a full W x H NTBC asset into standard GPU BC7 (Albedo), BC5 (Normal), and BC7 (ORM) blocks,
// AND optionally reconstructs decoded 9-channel float PBR for PSNR/MSE inspection.
static inline void ntbc_decode_to_bcn_cpu(const NTBCAsset *a,
                                          NTBCBlock16 *bc7_albedo,
                                          NTBCBlock16 *bc5_normal,
                                          NTBCBlock16 *bc7_orm,
                                          float *out_decoded_9ch) {
    uint32_t bx_cnt = a->width / 4u;
    uint32_t by_cnt = a->height / 4u;
    for (uint32_t by = 0u; by < by_cnt; ++by) {
        for (uint32_t bx = 0u; bx < bx_cnt; ++bx) {
            float alb[16][4], orm[16][4], nx[16], ny[16];
            for (uint32_t ty = 0u; ty < 4u; ++ty) {
                for (uint32_t tx = 0u; tx < 4u; ++tx) {
                    uint32_t px = bx * 4u + tx;
                    uint32_t py = by * 4u + ty;
                    float u = ((float)px + 0.5f) / (float)a->width;
                    float v = ((float)py + 0.5f) / (float)a->height;
                    float feat[NTBC_IN_DIM], pred[NTBC_OUT_DIM];
                    ntbc_sample_latents_fp8(a, u, v, feat);
                    ntbc_mlp_forward_fp8(&a->w_fp8, feat, pred);
                    uint32_t k = ty * 4u + tx;
                    alb[k][0] = pred[0]; alb[k][1] = pred[1]; alb[k][2] = pred[2]; alb[k][3] = 1.0f;
                    nx[k] = pred[3]; ny[k] = pred[4];
                    orm[k][0] = pred[6]; orm[k][1] = pred[7]; orm[k][2] = pred[8]; orm[k][3] = 1.0f;
                }
            }
            size_t bi = (size_t)by * bx_cnt + bx;
            NTBCBlock16 b_alb = ntbc_encode_bc7_mode6(alb);
            NTBCBlock16 b_nrm = ntbc_encode_bc5_block(nx, ny);
            NTBCBlock16 b_orm = ntbc_encode_bc7_mode6(orm);
            if (bc7_albedo) bc7_albedo[bi] = b_alb;
            if (bc5_normal) bc5_normal[bi] = b_nrm;
            if (bc7_orm)    bc7_orm[bi] = b_orm;

            if (out_decoded_9ch) {
                float d_alb[16][4], d_orm[16][4], d_nx[16], d_ny[16];
                ntbc_decode_bc7_mode6(b_alb, d_alb);
                ntbc_decode_bc5_block(b_nrm, d_nx, d_ny);
                ntbc_decode_bc7_mode6(b_orm, d_orm);
                for (uint32_t ty = 0u; ty < 4u; ++ty) {
                    for (uint32_t tx = 0u; tx < 4u; ++tx) {
                        uint32_t k = ty * 4u + tx;
                        float *dst = &out_decoded_9ch[((size_t)(by * 4u + ty) * a->width + (bx * 4u + tx)) * NTBC_PBR_CH];
                        float snx = d_nx[k] * 2.0f - 1.0f;
                        float sny = d_ny[k] * 2.0f - 1.0f;
                        float snz = sqrtf(fmaxf(0.0f, 1.0f - snx * snx - sny * sny));
                        dst[0] = d_alb[k][0]; dst[1] = d_alb[k][1]; dst[2] = d_alb[k][2];
                        dst[3] = d_nx[k];     dst[4] = d_ny[k];     dst[5] = snz * 0.5f + 0.5f;
                        dst[6] = d_orm[k][0]; dst[7] = d_orm[k][1]; dst[8] = d_orm[k][2];
                    }
                }
            }
        }
    }
}

#endif
