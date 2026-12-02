#include <metal_stdlib>
using namespace metal;

struct DGFBlock {
    uint words[32];
};

struct DGFBlockBounds {
    float4 center_radius;
    float4 cone_axis_cut;
};

struct DGFUniforms {
    float4x4 mvp;
    float4 frustum_planes[6];
    uint num_blocks;
    uint show_clusters;
    uint pad0;
    uint pad1;
};

struct DGFPayload {
    uint block_ids[32];
};

struct VertOut {
    float4 position [[position]];
    float3 world_pos [[user(locn0)]];
    uint cluster_id [[flat, user(locn1)]];
};

using DGFMeshOut = metal::mesh<VertOut, void, 64, 64, metal::topology::triangle>;

static inline bool sphere_in_frustum(float3 c, float r, constant float4 *planes) {
    for (int i = 0; i < 6; ++i) {
        if (dot(planes[i].xyz, c) + planes[i].w < -r)
            return false;
    }
    return true;
}

[[object, max_total_threadgroups_per_mesh_grid(32)]]
void dgf_object(object_data DGFPayload &payload [[payload]],
                mesh_grid_properties mgp,
                device const DGFBlockBounds *bounds [[buffer(0)]],
                constant DGFUniforms &u [[buffer(1)]],
                uint tid [[thread_index_in_threadgroup]],
                uint tgid [[threadgroup_position_in_grid]],
                uint simd_lane [[thread_index_in_simdgroup]]) {
    threadgroup atomic_uint tg_survive;
    if (tid == 0u) atomic_store_explicit(&tg_survive, 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);

    uint blk_id = tgid * 32u + tid;
    bool visible = false;
    if (blk_id < u.num_blocks) {
        float4 cr = bounds[blk_id].center_radius;
        visible = sphere_in_frustum(cr.xyz, cr.w, u.frustum_planes);
    }

    uint local_off = simd_prefix_exclusive_sum(visible ? 1u : 0u);
    uint sg_cnt = simd_sum(visible ? 1u : 0u);
    uint base = 0u;
    if (simd_lane == 0u && sg_cnt > 0u) {
        base = atomic_fetch_add_explicit(&tg_survive, sg_cnt, memory_order_relaxed);
    }
    base = simd_broadcast_first(base);
    if (visible) {
        payload.block_ids[base + local_off] = blk_id;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (tid == 0u) {
        uint total = atomic_load_explicit(&tg_survive, memory_order_relaxed);
        mgp.set_threadgroups_per_grid(uint3(total, 1u, 1u));
    }
}

static inline uint dgf_read_bits(const threadgroup uint *words, uint bit_pos, uint width) {
    uint widx = bit_pos >> 5u;
    uint shift = bit_pos & 31u;
    uint mask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    uint lo = words[widx] >> shift;
    if (shift + width <= 32u) return lo & mask;
    uint hi = words[widx + 1u] << (32u - shift);
    return (lo | hi) & mask;
}

static inline int dgf_sign_extend_24(uint v) {
    return int(v << 8u) >> 8;
}

static inline uint tg_exclusive_add(uint val,
                                    threadgroup uint *sg_totals,
                                    uint sg_id, uint sg_lane, uint n_sg,
                                    thread uint &total_out) {
    uint sg_ex = simd_prefix_exclusive_sum(val);
    uint sg_tot = simd_sum(val);
    if (sg_lane == 0u) sg_totals[sg_id] = sg_tot;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint base = 0u;
    uint total = 0u;
    for (uint i = 0u; i < n_sg; ++i) {
        if (i < sg_id) base += sg_totals[i];
        total += sg_totals[i];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    total_out = total;
    return base + sg_ex;
}

[[mesh]]
void dgf_mesh(DGFMeshOut out,
              const object_data DGFPayload &payload [[payload]],
              device const DGFBlock *blocks [[buffer(0)]],
              constant DGFUniforms &u [[buffer(1)]],
              uint tid [[thread_index_in_threadgroup]],
              uint tgid [[threadgroup_position_in_grid]],
              uint sg_id [[simdgroup_index_in_threadgroup]],
              uint sg_lane [[thread_index_in_simdgroup]],
              uint n_sg [[simdgroups_per_threadgroup]]) {
    threadgroup uint s_words[32];
    threadgroup uint s_sg_totals[4];
    threadgroup uint s_ctrl[64];
    threadgroup uint s_slot_base[64];
    threadgroup uint s_slot_vert[192];
    threadgroup uint3 s_tris[64];

    uint blk_id = payload.block_ids[tgid];
    if (tid < 32u) s_words[tid] = blocks[blk_id].words[tid];
    threadgroup_barrier(mem_flags::mem_threadgroup);

    uint w0 = s_words[0], w1 = s_words[1], w2 = s_words[2], w3 = s_words[3], w4 = s_words[4];
    uint magic = w0 & 0xfu;
    uint exponent = (w0 >> 4u) & 0xffu;
    uint num_verts = ((w0 >> 12u) & 0x3fu) + 1u;
    uint num_tris = ((w0 >> 18u) & 0x3fu) + 1u;
    uint x_bits = ((w0 >> 24u) & 0xfu) + 1u;
    uint y_bits = ((w0 >> 28u) & 0xfu) + 1u;
    uint z_bits = (w1 & 0xfu) + 1u;
    uint index_bits = ((w1 >> 4u) & 0x7u) + 1u;
    uint has_user_data = (w1 >> 7u) & 0x1u;
    int3 anchor = int3(dgf_sign_extend_24(w1 >> 8u),
                       dgf_sign_extend_24(w2 & 0xffffffu),
                       dgf_sign_extend_24(w3 & 0xffffffu));
    uint reuse_count = (w4 >> 16u) & 0xffu;

    if (magic != 6u) {
        if (tid == 0u) out.set_primitive_count(0u);
        return;
    }

    // 1. Parallel vertex unpack
    uint front_bit0 = 160u + has_user_data * 32u;
    uint v_stride = x_bits + y_bits + z_bits;
    if (tid < num_verts) {
        uint bp = front_bit0 + tid * v_stride;
        uint dx = dgf_read_bits(s_words, bp, x_bits);
        uint dy = dgf_read_bits(s_words, bp + x_bits, y_bits);
        uint dz = dgf_read_bits(s_words, bp + x_bits + y_bits, z_bits);
        int3 q = anchor + int3(int(dx), int(dy), int(dz));
        float3 pos = ldexp(float3(q), int3(int(exponent) - 127));
        VertOut vo;
        vo.position = u.mvp * float4(pos, 1.0f);
        vo.world_pos = pos;
        vo.cluster_id = blk_id;
        out.set_vertex(tid, vo);
    }

    // 2. Parallel control & slot prefix sum
    uint ctrl_bit0 = 1024u - 2u * num_tris;
    uint ctrl = (tid < num_tris) ? dgf_read_bits(s_words, ctrl_bit0 + 2u * tid, 2u) : 0u;
    uint slot_cnt = (tid < num_tris) ? ((ctrl == 0u) ? 3u : 1u) : 0u;
    uint n_slots = 0u;
    uint sbase = tg_exclusive_add(slot_cnt, s_sg_totals, sg_id, sg_lane, n_sg, n_slots);
    if (tid < num_tris) {
        s_ctrl[tid] = ctrl;
        s_slot_base[tid] = sbase;
    }

    // 3. Parallel is_first prefix sum + reuse index unpack
    uint is_first_bit0 = ctrl_bit0 - n_slots;
    uint reuse_bit0 = is_first_bit0 - reuse_count * index_bits;
    uint running_new = 0u;
    for (uint pass = 0u; pass < 3u; ++pass) {
        uint s = pass * 64u + tid;
        uint is_f = (s < n_slots) ? dgf_read_bits(s_words, is_first_bit0 + s, 1u) : 0u;
        uint pass_new = 0u;
        uint ex_f = tg_exclusive_add(is_f, s_sg_totals, sg_id, sg_lane, n_sg, pass_new);
        if (s < n_slots) {
            if (is_f != 0u) {
                s_slot_vert[s] = running_new + ex_f;
            } else {
                uint r = s - (running_new + ex_f);
                s_slot_vert[s] = dgf_read_bits(s_words, reuse_bit0 + r * index_bits, index_bits);
            }
        }
        running_new += pass_new;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    // 4. Parallel per-strip topology decode
    if (tid < num_tris && s_ctrl[tid] == 0u) {
        uint b0 = s_slot_base[tid];
        uint3 prev = uint3(s_slot_vert[b0], s_slot_vert[b0 + 1u], s_slot_vert[b0 + 2u]);
        uint3 pprev = prev;
        uint prev_ctrl = 0u;
        s_tris[tid] = prev;
        for (uint t = tid + 1u; t < num_tris; ++t) {
            uint c = s_ctrl[t];
            if (c == 0u) break;
            uint nv = s_slot_vert[s_slot_base[t]];
            uint3 cur;
            if (c == 1u) cur = uint3(prev.z, prev.y, nv);
            else if (c == 2u) cur = uint3(prev.x, prev.z, nv);
            else cur = (prev_ctrl == 1u) ? uint3(pprev.x, pprev.z, nv) : uint3(pprev.z, pprev.y, nv);
            s_tris[t] = cur;
            pprev = prev;
            prev = cur;
            prev_ctrl = c;
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (tid < num_tris) {
        uint3 tri = s_tris[tid];
        out.set_index(3u * tid + 0u, tri.x);
        out.set_index(3u * tid + 1u, tri.y);
        out.set_index(3u * tid + 2u, tri.z);
    }
    if (tid == 0u) out.set_primitive_count(num_tris);
}

fragment float4 dgf_fragment(VertOut in [[stage_in]],
                             constant DGFUniforms &u [[buffer(1)]]) {
    float3 n = normalize(cross(dfdx(in.world_pos), dfdy(in.world_pos)));
    float3 l = normalize(float3(0.55f, 0.75f, 0.35f));
    float ndl = max(abs(dot(n, l)), 0.12f);
    uint id = in.cluster_id;
    uint h = (id * 2654435761u) ^ (id >> 13u);
    float3 pal = float3(float(h & 255u), float((h >> 8u) & 255u), float((h >> 16u) & 255u)) / 255.0f * 0.75f + 0.20f;
    float3 base = (u.show_clusters != 0u) ? pal : float3(0.76f, 0.80f, 0.86f);
    return float4(base * (0.20f + 0.80f * ndl), 1.0f);
}
