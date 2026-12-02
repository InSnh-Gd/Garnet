#version 460
#extension GL_EXT_mesh_shader : require
#extension GL_KHR_shader_subgroup_arithmetic : require
#extension GL_KHR_shader_subgroup_ballot : require

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
layout(triangles, max_vertices = 64, max_primitives = 64) out;

struct DGFBlock {
    uint words[32];
};

layout(set = 0, binding = 0, std430) readonly buffer BlockBuf {
    DGFBlock blocks[];
};

layout(push_constant) uniform PushConsts {
    mat4 mvp;
    vec4 frustum_planes[6];
    uint num_blocks;
    uint show_clusters;
    uint pad0;
    uint pad1;
} pc;

struct TaskPayload {
    uint block_ids[32];
};

taskPayloadSharedEXT TaskPayload payload;

layout(location = 0) out vec3 v_world_pos[];
layout(location = 1) flat out uint v_cluster_id[];

shared uint s_words[32];
shared uint s_sg_totals[4];
shared uint s_ctrl[64];
shared uint s_slot_base[64];
shared uint s_slot_vert[192];
shared uvec3 s_tris[64];

uint read_bits(uint bit_pos, uint width) {
    uint widx = bit_pos >> 5u;
    uint shift = bit_pos & 31u;
    uint mask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    uint lo = s_words[widx] >> shift;
    if (shift + width <= 32u) return lo & mask;
    uint hi = s_words[widx + 1u] << (32u - shift);
    return (lo | hi) & mask;
}

int sign_extend_24(uint v) {
    return int(v << 8u) >> 8;
}

uint wg_exclusive_add(uint val, out uint total_out) {
    uint sg_ex = subgroupExclusiveAdd(val);
    uint sg_tot = subgroupAdd(val);
    if (subgroupElect()) s_sg_totals[gl_SubgroupID] = sg_tot;
    barrier();

    uint base = 0u;
    uint n_sg = gl_NumSubgroups;
    uint total = 0u;
    for (uint i = 0u; i < n_sg; ++i) {
        if (i < gl_SubgroupID) base += s_sg_totals[i];
        total += s_sg_totals[i];
    }
    barrier();
    total_out = total;
    return base + sg_ex;
}

void main() {
    uint tid = gl_LocalInvocationID.x;
    uint blk_id = payload.block_ids[gl_WorkGroupID.x];

    // Coalesced single cache-line (128 B) load into LDS.
    if (tid < 32u) {
        s_words[tid] = blocks[blk_id].words[tid];
    }
    barrier();

    uint w0 = s_words[0];
    uint w1 = s_words[1];
    uint w2 = s_words[2];
    uint w3 = s_words[3];
    uint w4 = s_words[4];

    uint magic = w0 & 0xfu;
    uint exponent = (w0 >> 4u) & 0xffu;
    uint num_verts = ((w0 >> 12u) & 0x3fu) + 1u;
    uint num_tris = ((w0 >> 18u) & 0x3fu) + 1u;
    uint x_bits = ((w0 >> 24u) & 0xfu) + 1u;
    uint y_bits = ((w0 >> 28u) & 0xfu) + 1u;
    uint z_bits = (w1 & 0xfu) + 1u;
    uint index_bits = ((w1 >> 4u) & 0x7u) + 1u;
    uint has_user_data = (w1 >> 7u) & 0x1u;
    ivec3 anchor = ivec3(
        sign_extend_24(w1 >> 8u),
        sign_extend_24(w2 & 0xffffffu),
        sign_extend_24(w3 & 0xffffffu)
    );
    uint reuse_count = (w4 >> 16u) & 0xffu;

    if (magic != 6u) {
        SetMeshOutputsEXT(0u, 0u);
        return;
    }

    SetMeshOutputsEXT(num_verts, num_tris);

    // 1. Parallel vertex decode (1:1 lane-to-vertex)
    uint front_bit0 = 160u + has_user_data * 32u;
    uint v_stride = x_bits + y_bits + z_bits;
    if (tid < num_verts) {
        uint bp = front_bit0 + tid * v_stride;
        uint dx = read_bits(bp, x_bits);
        uint dy = read_bits(bp + x_bits, y_bits);
        uint dz = read_bits(bp + x_bits + y_bits, z_bits);
        ivec3 q = anchor + ivec3(int(dx), int(dy), int(dz));
        int exp_shift = int(exponent) - 127;
        vec3 pos = ldexp(vec3(q), ivec3(exp_shift));
        gl_MeshVerticesEXT[tid].gl_Position = pc.mvp * vec4(pos, 1.0);
        v_world_pos[tid] = pos;
        v_cluster_id[tid] = blk_id;
    }

    // 2. Parallel strip control & slot-offset prefix sum
    uint ctrl_bit0 = 1024u - 2u * num_tris;
    uint ctrl = (tid < num_tris) ? read_bits(ctrl_bit0 + 2u * tid, 2u) : 0u;
    uint slot_cnt = (tid < num_tris) ? ((ctrl == 0u) ? 3u : 1u) : 0u;
    uint n_slots = 0u;
    uint sbase = wg_exclusive_add(slot_cnt, n_slots);
    if (tid < num_tris) {
        s_ctrl[tid] = ctrl;
        s_slot_base[tid] = sbase;
    }

    // 3. Parallel is_first prefix sum + reuse index unpack (up to 192 slots in 3 x 64 passes)
    uint is_first_bit0 = ctrl_bit0 - n_slots;
    uint reuse_bit0 = is_first_bit0 - reuse_count * index_bits;
    uint running_new = 0u;
    for (uint pass = 0u; pass < 3u; ++pass) {
        uint s = pass * 64u + tid;
        uint is_f = (s < n_slots) ? read_bits(is_first_bit0 + s, 1u) : 0u;
        uint pass_new = 0u;
        uint ex_f = wg_exclusive_add(is_f, pass_new);
        if (s < n_slots) {
            if (is_f != 0u) {
                s_slot_vert[s] = running_new + ex_f;
            } else {
                uint r = s - (running_new + ex_f);
                s_slot_vert[s] = read_bits(reuse_bit0 + r * index_bits, index_bits);
            }
        }
        running_new += pass_new;
    }
    barrier();

    // 4. Parallel per-strip reconstruction (each RESTART head decodes its own strip)
    if (tid < num_tris && s_ctrl[tid] == 0u) {
        uint b0 = s_slot_base[tid];
        uvec3 prev = uvec3(s_slot_vert[b0], s_slot_vert[b0 + 1u], s_slot_vert[b0 + 2u]);
        uvec3 pprev = prev;
        uint prev_ctrl = 0u;
        s_tris[tid] = prev;
        for (uint t = tid + 1u; t < num_tris; ++t) {
            uint c = s_ctrl[t];
            if (c == 0u) break;
            uint nv = s_slot_vert[s_slot_base[t]];
            uvec3 cur;
            if (c == 1u) {
                cur = uvec3(prev.z, prev.y, nv);
            } else if (c == 2u) {
                cur = uvec3(prev.x, prev.z, nv);
            } else {
                cur = (prev_ctrl == 1u) ? uvec3(pprev.x, pprev.z, nv) : uvec3(pprev.z, pprev.y, nv);
            }
            s_tris[t] = cur;
            pprev = prev;
            prev = cur;
            prev_ctrl = c;
        }
    }
    barrier();

    // 5. Parallel primitive export
    if (tid < num_tris) {
        gl_PrimitiveTriangleIndicesEXT[tid] = s_tris[tid];
    }
}
