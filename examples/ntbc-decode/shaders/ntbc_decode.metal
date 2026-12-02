#include <metal_stdlib>
#include <metal_tensor>
#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
using namespace metal;
using namespace mpp;

// Pure 3-tensor Metal 4 matmul2d kernel: hits garnet-wmma-spv hardware WMMA fast path today
// and scales cleanly to fused inline WMMA on 256x256 MALL-resident streaming pages.
kernel void ntbc_matmul2d_64x64(tensor<device half, dextents<int, 2>> a [[buffer(0)]],
                                tensor<device half, dextents<int, 2>> b [[buffer(1)]],
                                tensor<device float, dextents<int, 2>> c [[buffer(2)]],
                                uint2 group [[threadgroup_position_in_grid]]) {
    constexpr auto desc = tensor_ops::matmul2d_descriptor(64, 64, 0);
    tensor_ops::matmul2d<desc, execution_simdgroups<4>> op;
    auto left = a.slice(0, group.y * 64);
    auto right = b.slice(group.x * 64, 0);
    auto result = c.slice(group.x * 64, group.y * 64);
    op.run(left, right, result);
}

kernel void ntbc_matmul2d_64x16(tensor<device half, dextents<int, 2>> a [[buffer(0)]],
                                tensor<device half, dextents<int, 2>> b [[buffer(1)]],
                                tensor<device float, dextents<int, 2>> c [[buffer(2)]],
                                uint2 group [[threadgroup_position_in_grid]]) {
    constexpr auto desc = tensor_ops::matmul2d_descriptor(64, 16, 0);
    tensor_ops::matmul2d<desc, execution_simdgroups<4>> op;
    auto left = a.slice(0, group.y * 64);
    auto right = b.slice(group.x * 16, 0);
    auto result = c.slice(group.x * 16, group.y * 64);
    op.run(left, right, result);
}

struct NTBCTileParams {
    uint tex_w;
    uint tex_h;
    uint tile_x0;
    uint tile_y0;
    uint tile_bx;
    uint tile_by;
    uint4 level_w;
    uint4 level_h;
    uint4 level_off;
};

kernel void ntbc_gather_latents(device const half *latents [[buffer(0)]],
                                device half *out_feat [[buffer(1)]],
                                constant NTBCTileParams &p [[buffer(2)]],
                                uint2 gid [[thread_position_in_grid]]) {
    uint tile_w = p.tile_bx * 4u;
    uint tile_h = p.tile_by * 4u;
    if (gid.x >= tile_w || gid.y >= tile_h) return;

    // Order texels by 4x4 BCn blocks so downstream packing reads 16 contiguous rows.
    uint bx = gid.x >> 2u, by = gid.y >> 2u;
    uint tx = gid.x & 3u,  ty = gid.y & 3u;
    uint row = (by * p.tile_bx + bx) * 16u + (ty * 4u + tx);

    float u = (float(p.tile_x0 + gid.x) + 0.5f) / float(p.tex_w);
    float v = (float(p.tile_y0 + gid.y) + 0.5f) / float(p.tex_h);
    const uint ch_cnt[4] = { 8u, 16u, 16u, 8u };
    const uint ch_off[4] = { 0u, 8u, 24u, 40u };

    for (uint l = 0u; l < 4u; ++l) {
        uint lw = p.level_w[l], lh = p.level_h[l], ch = ch_cnt[l], base = p.level_off[l];
        float fx = clamp(u, 0.0f, 1.0f) * float(lw - 1u);
        float fy = clamp(v, 0.0f, 1.0f) * float(lh - 1u);
        uint x0 = uint(fx), y0 = uint(fy);
        uint x1 = min(x0 + 1u, lw - 1u), y1 = min(y0 + 1u, lh - 1u);
        float wx = fx - float(x0), wy = fy - float(y0);
        float w00 = (1.0f - wx) * (1.0f - wy), w10 = wx * (1.0f - wy);
        float w01 = (1.0f - wx) * wy,          w11 = wx * wy;
        uint p00 = base + (y0 * lw + x0) * ch, p10 = base + (y0 * lw + x1) * ch;
        uint p01 = base + (y1 * lw + x0) * ch, p11 = base + (y1 * lw + x1) * ch;
        for (uint c = 0u; c < ch; ++c) {
            float val = w00 * float(latents[p00 + c]) + w10 * float(latents[p10 + c]) +
                        w01 * float(latents[p01 + c]) + w11 * float(latents[p11 + c]);
            out_feat[row * 48u + ch_off[l] + c] = half(val);
        }
    }
}

kernel void ntbc_bias_selu_f32_to_f16(device const float *in_buf [[buffer(0)]],
                                      device const half *bias [[buffer(1)]],
                                      device half *out_buf [[buffer(2)]],
                                      constant uint &total_elems [[buffer(3)]],
                                      uint gid [[thread_position_in_grid]]) {
    if (gid >= total_elems) return;
    float x = in_buf[gid] + float(bias[gid & 63u]);
    float y = (x > 0.0f) ? (1.050700987f * x) : (1.758099341f * (exp(x) - 1.0f));
    out_buf[gid] = half(y);
}

static inline void msl_write_bits_uint4(thread uint4 &blk, uint bit_pos, uint width, uint val) {
    uint idx = bit_pos >> 5u;
    uint sh = bit_pos & 31u;
    uint mask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    uint v = val & mask;
    blk[idx] |= (v << sh);
    if (sh + width > 32u) blk[idx + 1u] |= (v >> (32u - sh));
}

static inline uint2 msl_pack_bc4(thread const float *ch) {
    float mn = ch[0], mx = ch[0];
    for (int i = 1; i < 16; ++i) { mn = min(mn, ch[i]); mx = max(mx, ch[i]); }
    uint e0 = uint(clamp(mx, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint e1 = uint(clamp(mn, 0.0f, 1.0f) * 255.0f + 0.5f);
    if (e0 <= e1) { if (e0 < 255u) e0 = e1 + 1u; else e1 = e0 - 1u; }
    float f0 = float(e0) / 255.0f, f1 = float(e1) / 255.0f;
    float inv = (f0 > f1) ? (7.0f / (f0 - f1)) : 0.0f;
    uint lo = e0 | (e1 << 8u), hi = 0u;
    for (int i = 0; i < 16; ++i) {
        int q = clamp(int(rint((f0 - clamp(ch[i], 0.0f, 1.0f)) * inv)), 0, 7);
        uint code = (q == 0) ? 0u : ((q == 7) ? 1u : uint(q + 1));
        uint bit = 16u + uint(i) * 3u;
        if (bit < 32u) { lo |= (code << bit); if (bit + 3u > 32u) hi |= (code >> (32u - bit)); }
        else hi |= (code << (bit - 32u));
    }
    return uint2(lo, hi);
}

static inline uint4 msl_pack_bc7_mode6(thread const float4 *tex) {
    float4 mu = float4(0.0f), mn = tex[0], mx = tex[0];
    for (int i = 0; i < 16; ++i) { mu += tex[i]; mn = min(mn, tex[i]); mx = max(mx, tex[i]); }
    mu *= (1.0f / 16.0f);
    float4 span = mx - mn;
    int dom = (span.y > span.x && span.y >= span.z) ? 1 : ((span.z > span.x) ? 2 : 0);
    float4 cov = float4(0.0f);
    for (int i = 0; i < 16; ++i) { float4 d = tex[i] - mu; cov += d * d[dom]; }
    float4 dir = float4(cov.x < 0.0f ? -span.x : span.x, cov.y < 0.0f ? -span.y : span.y,
                        cov.z < 0.0f ? -span.z : span.z, cov.w < 0.0f ? -span.w : span.w);
    float dlen = length(dir);
    float4 ep0 = mn, ep1 = mx;
    if (dlen > 1e-6f) {
        dir /= dlen;
        float tmin = 1e30f, tmax = -1e30f;
        for (int i = 0; i < 16; ++i) { float t = dot(tex[i] - mu, dir); tmin = min(tmin, t); tmax = max(tmax, t); }
        ep0 = clamp(mu + dir * tmin, 0.0f, 1.0f);
        ep1 = clamp(mu + dir * tmax, 0.0f, 1.0f);
    }
    uint4 e0 = uint4(ep0 * 255.0f + 0.5f), e1 = uint4(ep1 * 255.0f + 0.5f);
    uint p0 = (((e0.x & 1u) + (e0.y & 1u) + (e0.z & 1u) + (e0.w & 1u)) >= 2u) ? 1u : 0u;
    uint p1 = (((e1.x & 1u) + (e1.y & 1u) + (e1.z & 1u) + (e1.w & 1u)) >= 2u) ? 1u : 0u;
    uint4 q0 = ((e0 >> 1u) << 1u) | uint4(p0), q1 = ((e1 >> 1u) << 1u) | uint4(p1);
    float4 axis = float4(q1) - float4(q0);
    float len2 = dot(axis, axis);
    uint idx[16];
    for (int i = 0; i < 16; ++i) {
        idx[i] = (len2 < 1e-4f) ? 0u : uint(clamp(int(rint(clamp(dot(clamp(tex[i], 0.0f, 1.0f) * 255.0f - float4(q0), axis) / len2, 0.0f, 1.0f) * 15.0f)), 0, 15));
    }
    if (idx[0] >= 8u) {
        uint4 tq = q0; q0 = q1; q1 = tq; uint tp = p0; p0 = p1; p1 = tp;
        for (int i = 0; i < 16; ++i) idx[i] = 15u - idx[i];
    }
    uint4 out_blk = uint4(0u);
    msl_write_bits_uint4(out_blk, 0u, 7u, 0x40u);
    msl_write_bits_uint4(out_blk, 7u, 7u, q0.x >> 1u);  msl_write_bits_uint4(out_blk, 14u, 7u, q1.x >> 1u);
    msl_write_bits_uint4(out_blk, 21u, 7u, q0.y >> 1u); msl_write_bits_uint4(out_blk, 28u, 7u, q1.y >> 1u);
    msl_write_bits_uint4(out_blk, 35u, 7u, q0.z >> 1u); msl_write_bits_uint4(out_blk, 42u, 7u, q1.z >> 1u);
    msl_write_bits_uint4(out_blk, 49u, 7u, q0.w >> 1u); msl_write_bits_uint4(out_blk, 56u, 7u, q1.w >> 1u);
    msl_write_bits_uint4(out_blk, 63u, 1u, p0);         msl_write_bits_uint4(out_blk, 64u, 1u, p1);
    msl_write_bits_uint4(out_blk, 65u, 3u, idx[0] & 7u);
    for (int i = 1; i < 16; ++i) msl_write_bits_uint4(out_blk, 68u + uint(i - 1) * 4u, 4u, idx[i] & 15u);
    return out_blk;
}

kernel void ntbc_pack_bcn_blocks(device const float *mlp_out [[buffer(0)]],
                                 device const half *bias3 [[buffer(1)]],
                                 device uint4 *bc7_albedo [[buffer(2)]],
                                 device uint4 *bc5_normal [[buffer(3)]],
                                 device uint4 *bc7_orm [[buffer(4)]],
                                 constant uint &num_blocks [[buffer(5)]],
                                 uint blk_id [[thread_position_in_grid]]) {
    if (blk_id >= num_blocks) return;
    float4 alb[16], orm[16];
    float nx[16], ny[16];
    for (uint i = 0u; i < 16u; ++i) {
        uint base = (blk_id * 16u + i) * 16u;
        float p[9];
        for (uint c = 0u; c < 9u; ++c) {
            float x = clamp(mlp_out[base + c] + float(bias3[c]), -16.0f, 16.0f);
            p[c] = 1.0f / (1.0f + exp(-x));
        }
        alb[i] = float4(p[0], p[1], p[2], 1.0f);
        nx[i] = p[3]; ny[i] = p[4];
        orm[i] = float4(p[6], p[7], p[8], 1.0f);
    }
    bc7_albedo[blk_id] = msl_pack_bc7_mode6(alb);
    bc5_normal[blk_id] = uint4(msl_pack_bc4(nx), msl_pack_bc4(ny));
    bc7_orm[blk_id] = msl_pack_bc7_mode6(orm);
}
