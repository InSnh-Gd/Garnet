#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "garnet_mlfg_weights.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

struct Sha256Ctx {
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    uint8_t block[64]{};
    size_t block_len = 0;
    uint64_t total_bytes = 0;

    void transform(const uint8_t b[64]) {
        uint32_t w[64];
        for (size_t i = 0; i < 16; ++i) {
            w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
                   ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
        }
        for (size_t i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr32(w[i - 15], 7u) ^ rotr32(w[i - 15], 18u) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr32(w[i - 2], 17u) ^ rotr32(w[i - 2], 19u) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (size_t i = 0; i < 64; ++i) {
            const uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = hh + s1 + ch + kSha256K[i] + w[i];
            const uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
            const uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
            const uint32_t t2 = s0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = bb; bb = a; a = t1 + t2;
        }
        h[0] += a; h[1] += bb; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void update(const uint8_t *data, size_t len) {
        if (!data || !len) return;
        total_bytes += len;
        size_t pos = 0;
        if (block_len > 0) {
            const size_t take = (64u - block_len < len) ? (64u - block_len) : len;
            std::memcpy(block + block_len, data, take);
            block_len += take;
            pos += take;
            if (block_len == 64u) {
                transform(block);
                block_len = 0;
            }
        }
        while (pos + 64u <= len) {
            transform(data + pos);
            pos += 64u;
        }
        if (pos < len) {
            block_len = len - pos;
            std::memcpy(block, data + pos, block_len);
        }
    }

    void finish(uint8_t out[32]) {
        const uint64_t total_bits = total_bytes * 8ull;
        block[block_len++] = 0x80u;
        if (block_len > 56u) {
            std::memset(block + block_len, 0, 64u - block_len);
            transform(block);
            block_len = 0;
        }
        std::memset(block + block_len, 0, 56u - block_len);
        for (size_t i = 0; i < 8; ++i)
            block[56u + i] = (uint8_t)(total_bits >> (56u - i * 8u));
        transform(block);
        for (size_t i = 0; i < 8; ++i) {
            out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
            out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
            out[i * 4 + 3] = (uint8_t)(h[i]);
        }
    }
};

inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t read_le64(const uint8_t *p) {
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}
inline float read_le_f32(const uint8_t *p) {
    const uint32_t bits = read_le32(p);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}
inline void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}
inline void write_le64(uint8_t *p, uint64_t v) {
    write_le32(p, (uint32_t)(v & 0xffffffffu));
    write_le32(p + 4, (uint32_t)(v >> 32));
}
inline void write_le_f32(uint8_t *p, float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    write_le32(p, bits);
}

inline bool ct_equal32(const uint8_t a[32], const uint8_t b[32]) {
    uint8_t diff = 0;
    for (size_t i = 0; i < 32; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

inline bool is_safe_env_context() {
    if (!geteuid() || getuid() != geteuid() || getgid() != getegid()) return false;
#ifdef __APPLE__
    if (issetugid()) return false;
#endif
    return true;
}

} // namespace

void garnet_mlfg_sha256_2(const void *a, size_t len_a, const void *b, size_t len_b, uint8_t digest[32]) {
    Sha256Ctx ctx;
    if (a && len_a) ctx.update(static_cast<const uint8_t *>(a), len_a);
    if (b && len_b) ctx.update(static_cast<const uint8_t *>(b), len_b);
    ctx.finish(digest);
}

uint16_t garnet_mlfg_f32_to_f16(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = (int32_t)((bits >> 23) & 0xffu) - 127;
    const uint32_t mant = bits & 0x007fffffu;

    if (exp == 128) return (uint16_t)(sign | 0x7c00u | (mant ? 0x0200u : 0u));
    if (exp > 15) return (uint16_t)(sign | 0x7bffu); /* saturate finite max */
    if (exp < -14) {
        if (exp < -24) return (uint16_t)sign;
        const uint32_t shifted = (mant | 0x00800000u) >> (uint32_t)(-14 - exp + 13);
        return (uint16_t)(sign | shifted);
    }
    const uint32_t round_bit = (mant >> 12) & 1u;
    uint32_t h = sign | ((uint32_t)(exp + 15) << 10) | (mant >> 13);
    h += round_bit;
    return (uint16_t)h;
}

float garnet_mlfg_f16_to_f32(uint16_t bits) {
    const uint32_t sign = ((uint32_t)bits & 0x8000u) << 16;
    const uint32_t exp = (bits >> 10) & 0x1fu;
    const uint32_t mant = bits & 0x03ffu;
    uint32_t out = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            out = sign;
        } else {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x0400u) == 0u) { m <<= 1; --e; }
            m &= 0x03ffu;
            out = sign | ((uint32_t)(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        out = sign | 0x7f800000u | (mant << 13);
    } else {
        out = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &out, sizeof(f));
    return f;
}

uint8_t garnet_mlfg_f32_to_e4m3(float value) {
    if (!std::isfinite(value)) return 0x7fu; /* E4M3FN NaN */
    const uint8_t sign = (value < 0.0f) ? 0x80u : 0x00u;
    float a = std::fabs(value);
    if (a == 0.0f) return sign;
    if (a >= 448.0f) return (uint8_t)(sign | 0x7eu); /* max finite 448.0 */

    /* Subnormal range: exponent = 0, value = m * 2^-9, m in 0..7 */
    if (a < 0.015625f) {
        const uint32_t m = (uint32_t)std::lround(a * 512.0f);
        if (m >= 8u) return (uint8_t)(sign | 0x08u);
        return (uint8_t)(sign | (m & 0x7u));
    }

    int exp2 = 0;
    const float frac = std::frexp(a, &exp2); /* a = frac * 2^exp2, frac in [0.5, 1.0) */
    int e = (exp2 - 1) + 7;                  /* bias = 7 */
    uint32_t m = (uint32_t)std::lround((frac * 2.0f - 1.0f) * 8.0f);
    if (m >= 8u) { m = 0u; ++e; }
    if (e >= 15) {
        if (e > 15 || m >= 7u) return (uint8_t)(sign | 0x7eu);
    }
    if (e <= 0) return sign;
    return (uint8_t)(sign | ((uint32_t)e << 3) | (m & 0x7u));
}

float garnet_mlfg_e4m3_to_f32(uint8_t bits) {
    const float sign = (bits & 0x80u) ? -1.0f : 1.0f;
    const uint32_t exp = (bits >> 3) & 0x0fu;
    const uint32_t mant = bits & 0x07u;
    if (exp == 15u && mant == 7u) return std::nanf("");
    if (exp == 0u) return sign * std::ldexp((float)mant, -9);
    return sign * std::ldexp(1.0f + (float)mant * 0.125f, (int)exp - 7);
}

void garnet_mlfg_weights_init_baseline(garnet_mlfg_weights_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->arch_profile = GARNET_MLFG_ARCH_RDNA4_FP8;
    out->flags = 0u;
    out->source = GARNET_MLFG_WEIGHT_SOURCE_BASELINE;

    float w[GARNET_MLFG_LAYER_COUNT][GARNET_MLFG_LAYER_ELEMENTS]{};

    /* Layer 0 (ReLU): split signed flow (x[11], x[12]) into pos/neg halves and pass phase/edge/energy.
     * Row-major: W0[in_ch * 16 + out_ch]. */
    w[0][11 * 16 + 0] =  1.0f; /* h[0] = ReLU(+flow_x) */
    w[0][11 * 16 + 1] = -1.0f; /* h[1] = ReLU(-flow_x) */
    w[0][12 * 16 + 2] =  1.0f; /* h[2] = ReLU(+flow_y) */
    w[0][12 * 16 + 3] = -1.0f; /* h[3] = ReLU(-flow_y) */
    w[0][14 * 16 + 4] =  1.0f; /* h[4] = ReLU(t) */
    w[0][14 * 16 + 5] = -1.0f; /* h[5] = ReLU(1 - t) via bias +1.0 */
    w[0][13 * 16 + 6] =  1.0f; /* h[6] = ReLU(edge_signal) */
    w[0][15 * 16 + 7] =  1.0f; /* h[7] = ReLU(temporal_energy) */
    out->biases[0][5] =  1.0f;

    /* Layer 1 (linear): recombine exact bidirectional flow, phase-aligned mask logit, and confidence logit. */
    w[1][0 * 16 + 0] =  1.0f;  /* y[0] = flow0_x = h[0] - h[1] */
    w[1][1 * 16 + 0] = -1.0f;
    w[1][2 * 16 + 1] =  1.0f;  /* y[1] = flow0_y = h[2] - h[3] */
    w[1][3 * 16 + 1] = -1.0f;
    w[1][0 * 16 + 2] =  1.0f;  /* y[2] = flow1_x */
    w[1][1 * 16 + 2] = -1.0f;
    w[1][2 * 16 + 3] =  1.0f;  /* y[3] = flow1_y */
    w[1][3 * 16 + 3] = -1.0f;
    w[1][5 * 16 + 4] =  2.0f;  /* y[4] = mask_logit = 2*(1 - 2*t) */
    w[1][4 * 16 + 4] = -2.0f;
    w[1][6 * 16 + 8] = -1.5f;  /* y[8] = conf_logit = 2.0 - 1.5*edge - 3.0*energy */
    w[1][7 * 16 + 8] = -3.0f;
    out->biases[1][8] =  2.0f;

    for (uint32_t l = 0; l < GARNET_MLFG_LAYER_COUNT; ++l) {
        out->weight_scale[l] = 1.0f;
        out->act_scale[l] = 1.0f;
        for (uint32_t i = 0; i < GARNET_MLFG_LAYER_ELEMENTS; ++i) {
            out->fp16_weights[l][i] = garnet_mlfg_f32_to_f16(w[l][i]);
            out->fp8_weights[l][i] = garnet_mlfg_f32_to_e4m3(w[l][i]);
        }
    }

    uint8_t tmp[4096];
    const size_t n = garnet_mlfg_weights_serialize(out, GARNET_MLFG_DTYPE_FP16, tmp, sizeof(tmp));
    if (n >= GARNET_MLFG_WEIGHTS_HDR_BYTES)
        std::memcpy(out->sha256, tmp + 32, 32);
}

size_t garnet_mlfg_weights_serialize(const garnet_mlfg_weights_t *weights,
                                     garnet_mlfg_dtype_t storage_dtype,
                                     uint8_t *dst, size_t dst_cap) {
    if (!weights || !dst) return 0u;
    if (storage_dtype != GARNET_MLFG_DTYPE_FP16 && storage_dtype != GARNET_MLFG_DTYPE_FP8_E4M3)
        return 0u;

    const uint32_t elem_size = (storage_dtype == GARNET_MLFG_DTYPE_FP16) ? 2u : 1u;
    const uint32_t w_bytes = GARNET_MLFG_LAYER_ELEMENTS * elem_size;
    const uint32_t b_bytes = GARNET_MLFG_LAYER_DIM * 4u;
    const uint32_t table_bytes = GARNET_MLFG_LAYER_COUNT * GARNET_MLFG_LAYER_ENTRY_BYTES;
    const uint32_t payload_bytes = table_bytes + GARNET_MLFG_LAYER_COUNT * (w_bytes + b_bytes);
    const size_t total_bytes = (size_t)GARNET_MLFG_WEIGHTS_HDR_BYTES + (size_t)payload_bytes;
    if (total_bytes > dst_cap || total_bytes > GARNET_MLFG_MAX_FILE_BYTES) return 0u;

    std::memset(dst, 0, total_bytes);
    write_le32(dst + 0, GARNET_MLFG_WEIGHTS_MAGIC);
    write_le32(dst + 4, GARNET_MLFG_WEIGHTS_VERSION);
    write_le32(dst + 8, weights->arch_profile ? weights->arch_profile : GARNET_MLFG_ARCH_GENERIC_F16);
    write_le32(dst + 12, GARNET_MLFG_LAYER_COUNT);
    write_le32(dst + 16, payload_bytes);
    write_le32(dst + 20, weights->flags & GARNET_MLFG_WEIGHT_FLAG_TRAINED);
    write_le64(dst + 24, 0ull);

    uint32_t data_cursor = GARNET_MLFG_WEIGHTS_HDR_BYTES + table_bytes;
    for (uint32_t l = 0; l < GARNET_MLFG_LAYER_COUNT; ++l) {
        if (!std::isfinite(weights->weight_scale[l]) || weights->weight_scale[l] <= 0.0f ||
            !std::isfinite(weights->act_scale[l]) || weights->act_scale[l] <= 0.0f)
            return 0u;

        const uint32_t w_off = data_cursor;
        data_cursor += w_bytes;
        const uint32_t b_off = data_cursor;
        data_cursor += b_bytes;

        uint8_t *entry = dst + GARNET_MLFG_WEIGHTS_HDR_BYTES + l * GARNET_MLFG_LAYER_ENTRY_BYTES;
        write_le32(entry + 0, l);
        write_le32(entry + 4, GARNET_MLFG_LAYER_DIM);
        write_le32(entry + 8, GARNET_MLFG_LAYER_DIM);
        write_le32(entry + 12, (uint32_t)storage_dtype);
        write_le32(entry + 16, w_off);
        write_le32(entry + 20, w_bytes);
        write_le32(entry + 24, b_off);
        write_le32(entry + 28, b_bytes);
        write_le_f32(entry + 32, weights->weight_scale[l]);
        write_le_f32(entry + 36, weights->act_scale[l]);

        if (storage_dtype == GARNET_MLFG_DTYPE_FP16) {
            for (uint32_t i = 0; i < GARNET_MLFG_LAYER_ELEMENTS; ++i) {
                const uint16_t h = weights->fp16_weights[l][i];
                dst[w_off + i * 2 + 0] = (uint8_t)(h & 0xffu);
                dst[w_off + i * 2 + 1] = (uint8_t)((h >> 8) & 0xffu);
            }
        } else {
            std::memcpy(dst + w_off, weights->fp8_weights[l], w_bytes);
        }
        for (uint32_t i = 0; i < GARNET_MLFG_LAYER_DIM; ++i)
            write_le_f32(dst + b_off + i * 4u, weights->biases[l][i]);
    }

    uint8_t digest[32];
    garnet_mlfg_sha256_2(dst, 32u, dst + GARNET_MLFG_WEIGHTS_HDR_BYTES, payload_bytes, digest);
    std::memcpy(dst + 32u, digest, 32u);
    return total_bytes;
}

bool garnet_mlfg_weights_parse(const uint8_t *data, size_t size, garnet_mlfg_weights_t *out) {
    if (!data || !out || size < GARNET_MLFG_WEIGHTS_HDR_BYTES || size > GARNET_MLFG_MAX_FILE_BYTES)
        return false;

    const uint32_t magic = read_le32(data + 0);
    const uint32_t version = read_le32(data + 4);
    const uint32_t arch = read_le32(data + 8);
    const uint32_t layer_count = read_le32(data + 12);
    const uint32_t payload_bytes = read_le32(data + 16);
    const uint32_t flags = read_le32(data + 20);
    const uint64_t reserved = read_le64(data + 24);

    if (magic != GARNET_MLFG_WEIGHTS_MAGIC || version != GARNET_MLFG_WEIGHTS_VERSION) return false;
    if (arch != GARNET_MLFG_ARCH_GENERIC_F16 && arch != GARNET_MLFG_ARCH_RDNA4_FP8) return false;
    if (layer_count != GARNET_MLFG_LAYER_COUNT || layer_count > GARNET_MLFG_MAX_LAYERS) return false;
    if ((flags & ~GARNET_MLFG_WEIGHT_FLAG_TRAINED) != 0u || reserved != 0ull) return false;
    if ((size_t)payload_bytes != size - GARNET_MLFG_WEIGHTS_HDR_BYTES) return false;

    uint8_t computed[32];
    garnet_mlfg_sha256_2(data, 32u, data + GARNET_MLFG_WEIGHTS_HDR_BYTES, payload_bytes, computed);
    if (!ct_equal32(computed, data + 32u)) return false;

    const size_t table_end = (size_t)GARNET_MLFG_WEIGHTS_HDR_BYTES +
                             (size_t)layer_count * (size_t)GARNET_MLFG_LAYER_ENTRY_BYTES;
    if (table_end > size) return false;

    garnet_mlfg_weights_t parsed{};
    parsed.arch_profile = arch;
    parsed.flags = flags;
    parsed.source = (flags & GARNET_MLFG_WEIGHT_FLAG_TRAINED)
        ? GARNET_MLFG_WEIGHT_SOURCE_TRAINED : GARNET_MLFG_WEIGHT_SOURCE_BASELINE;
    std::memcpy(parsed.sha256, computed, 32u);

    bool seen[GARNET_MLFG_LAYER_COUNT] = {false, false};
    for (uint32_t i = 0; i < layer_count; ++i) {
        const uint8_t *e = data + GARNET_MLFG_WEIGHTS_HDR_BYTES + i * GARNET_MLFG_LAYER_ENTRY_BYTES;
        const uint32_t lid = read_le32(e + 0);
        const uint32_t rows = read_le32(e + 4);
        const uint32_t cols = read_le32(e + 8);
        const uint32_t dtype = read_le32(e + 12);
        const uint32_t w_off = read_le32(e + 16);
        const uint32_t w_bytes = read_le32(e + 20);
        const uint32_t b_off = read_le32(e + 24);
        const uint32_t b_bytes = read_le32(e + 28);
        const float w_scale = read_le_f32(e + 32);
        const float a_scale = read_le_f32(e + 36);

        if (lid >= GARNET_MLFG_LAYER_COUNT || seen[lid]) return false;
        if (rows != GARNET_MLFG_LAYER_DIM || cols != GARNET_MLFG_LAYER_DIM) return false;
        if (dtype != GARNET_MLFG_DTYPE_FP16 && dtype != GARNET_MLFG_DTYPE_FP8_E4M3) return false;
        const uint32_t expected_w_bytes = (dtype == GARNET_MLFG_DTYPE_FP16)
            ? (GARNET_MLFG_LAYER_ELEMENTS * 2u) : GARNET_MLFG_LAYER_ELEMENTS;
        if (w_bytes != expected_w_bytes || b_bytes != GARNET_MLFG_LAYER_DIM * 4u) return false;
        if ((w_off & 3u) != 0u || (b_off & 3u) != 0u) return false;
        if ((size_t)w_off < table_end || (size_t)w_off > size || (size_t)w_bytes > size - (size_t)w_off)
            return false;
        if ((size_t)b_off < table_end || (size_t)b_off > size || (size_t)b_bytes > size - (size_t)b_off)
            return false;
        if (!std::isfinite(w_scale) || w_scale <= 0.0f || !std::isfinite(a_scale) || a_scale <= 0.0f)
            return false;

        seen[lid] = true;
        parsed.weight_scale[lid] = w_scale;
        parsed.act_scale[lid] = a_scale;

        if (dtype == GARNET_MLFG_DTYPE_FP16) {
            for (uint32_t k = 0; k < GARNET_MLFG_LAYER_ELEMENTS; ++k) {
                const uint16_t h = (uint16_t)data[w_off + k * 2] | ((uint16_t)data[w_off + k * 2 + 1] << 8);
                const float f = garnet_mlfg_f16_to_f32(h);
                if (!std::isfinite(f)) return false;
                parsed.fp16_weights[lid][k] = h;
                parsed.fp8_weights[lid][k] = garnet_mlfg_f32_to_e4m3(f / w_scale);
            }
        } else {
            for (uint32_t k = 0; k < GARNET_MLFG_LAYER_ELEMENTS; ++k) {
                const uint8_t q = data[w_off + k];
                const float f = garnet_mlfg_e4m3_to_f32(q);
                if (!std::isfinite(f)) return false;
                parsed.fp8_weights[lid][k] = q;
                parsed.fp16_weights[lid][k] = garnet_mlfg_f32_to_f16(f * w_scale);
            }
        }

        for (uint32_t k = 0; k < GARNET_MLFG_LAYER_DIM; ++k) {
            const float b = read_le_f32(data + b_off + k * 4u);
            if (!std::isfinite(b)) return false;
            parsed.biases[lid][k] = b;
        }
    }

    *out = parsed;
    return true;
}

bool garnet_mlfg_weights_load_file(const char *path, garnet_mlfg_weights_t *out) {
    if (!path || path[0] != '/' || !out) return false;

    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;

    struct stat st{};
    const bool stat_ok = (fstat(fd, &st) == 0) && S_ISREG(st.st_mode) &&
                         st.st_size >= (off_t)GARNET_MLFG_WEIGHTS_HDR_BYTES &&
                         st.st_size <= (off_t)GARNET_MLFG_MAX_FILE_BYTES;
    if (!stat_ok) {
        close(fd);
        return false;
    }

    const size_t expected = (size_t)st.st_size;
    std::vector<uint8_t> buf(expected);
    size_t got = 0;
    while (got < expected) {
        const ssize_t n = read(fd, buf.data() + got, expected - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(fd);
            return false;
        }
        got += (size_t)n;
    }
    close(fd);

    return garnet_mlfg_weights_parse(buf.data(), buf.size(), out);
}

bool garnet_mlfg_weights_load_env(garnet_mlfg_weights_t *out) {
    if (!out || !is_safe_env_context()) return false;
    const char *path = std::getenv("GARNET_MLFG_WEIGHTS_PATH");
    if (!path || !path[0]) return false;
    return garnet_mlfg_weights_load_file(path, out);
}

bool garnet_mlfg_path_has_trained_weights(const char *path) {
    if (!path || !path[0]) return false;
    garnet_mlfg_weights_t tmp{};
    return garnet_mlfg_weights_load_file(path, &tmp) &&
           tmp.source == GARNET_MLFG_WEIGHT_SOURCE_TRAINED;
}

bool garnet_mlfg_has_trained_weights(void) {
    if (!is_safe_env_context()) return false;
    return garnet_mlfg_path_has_trained_weights(std::getenv("GARNET_MLFG_WEIGHTS_PATH"));
}

void garnet_mlfg_eval_confidence(const garnet_mlfg_gpu_stats_t *stats,
                                 bool force_reset,
                                 garnet_afmf_ml_confidence_t *out) {
    if (!out) return;
    if (force_reset) {
        out->confidence = 0.0f;
        out->mean_motion_px = 0.0f;
        out->scene_cut_score = 1.0f;
        out->scene_cut = 1u;
        return;
    }
    if (!stats || stats->sample_count == 0u) {
        out->confidence = 1.0f;
        out->mean_motion_px = 0.0f;
        out->scene_cut_score = 0.0f;
        out->scene_cut = 0u;
        return;
    }

    const float inv_n = 1.0f / (float)stats->sample_count;
    const float mean_diff = ((float)stats->sum_abs_diff / 1024.0f) * inv_n;
    const float mean_motion = ((float)stats->sum_flow_mag / 64.0f) * inv_n;
    const float disocc_ratio = (float)stats->disocc_count * inv_n;

    float scd_score = mean_diff / 0.32f;
    if (scd_score < 0.0f) scd_score = 0.0f;
    if (scd_score > 1.0f) scd_score = 1.0f;
    const uint32_t scene_cut = (mean_diff > 0.32f) ? 1u : 0u;

    float conf = 1.0f - (0.65f * scd_score + 0.35f * disocc_ratio);
    if (scene_cut) conf = 0.0f;
    if (conf < 0.0f) conf = 0.0f;
    if (conf > 1.0f) conf = 1.0f;

    out->confidence = conf;
    out->mean_motion_px = mean_motion;
    out->scene_cut_score = scd_score;
    out->scene_cut = scene_cut;
}

bool garnet_mlfg_reference_mlp(const garnet_mlfg_weights_t *weights,
                               bool use_fp8,
                               const float in_feat[GARNET_MLFG_LAYER_DIM],
                               float out_pred[GARNET_MLFG_LAYER_DIM]) {
    if (!weights || !in_feat || !out_pred) return false;
    float cur[GARNET_MLFG_LAYER_DIM];
    float next[GARNET_MLFG_LAYER_DIM];
    for (uint32_t i = 0; i < GARNET_MLFG_LAYER_DIM; ++i) {
        if (!std::isfinite(in_feat[i])) return false;
        cur[i] = garnet_mlfg_f16_to_f32(garnet_mlfg_f32_to_f16(in_feat[i]));
    }

    for (uint32_t l = 0; l < GARNET_MLFG_LAYER_COUNT; ++l) {
        const float inv_a = 1.0f / weights->act_scale[l];
        const float deq = weights->act_scale[l] * weights->weight_scale[l];
        for (uint32_t col = 0; col < GARNET_MLFG_LAYER_DIM; ++col) {
            float acc = 0.0f;
            for (uint32_t k = 0; k < GARNET_MLFG_LAYER_DIM; ++k) {
                if (use_fp8) {
                    const float a = garnet_mlfg_e4m3_to_f32(garnet_mlfg_f32_to_e4m3(cur[k] * inv_a));
                    const float b = garnet_mlfg_e4m3_to_f32(weights->fp8_weights[l][k * GARNET_MLFG_LAYER_DIM + col]);
                    acc += a * b;
                } else {
                    const float a = cur[k];
                    const float b = garnet_mlfg_f16_to_f32(weights->fp16_weights[l][k * GARNET_MLFG_LAYER_DIM + col]);
                    acc += a * b;
                }
            }
            float v = (use_fp8 ? (acc * deq) : acc) + weights->biases[l][col];
            if (l == 0u && v < 0.0f) v = 0.0f; /* Layer 0 ReLU */
            if (v > 65504.0f) v = 65504.0f;
            if (v < -65504.0f) v = -65504.0f;
            next[col] = garnet_mlfg_f16_to_f32(garnet_mlfg_f32_to_f16(v));
            if (!std::isfinite(next[col])) return false;
        }
        std::memcpy(cur, next, sizeof(cur));
    }

    std::memcpy(out_pred, cur, sizeof(cur));
    return true;
}
