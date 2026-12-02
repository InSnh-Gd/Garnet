#version 460
#extension GL_EXT_mesh_shader : require
#extension GL_KHR_shader_subgroup_ballot : require

layout(local_size_x = 32, local_size_y = 1, local_size_z = 1) in;

struct DGFBlockBounds {
    vec4 center_radius; // xyz = center, w = radius
    vec4 cone_axis_cut; // xyz = axis, w = cutoff
};

layout(set = 0, binding = 1, std430) readonly buffer BoundsBuf {
    DGFBlockBounds bounds[];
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
shared uint s_survive_count;

bool sphere_in_frustum(vec3 c, float r) {
    for (int i = 0; i < 6; ++i) {
        if (dot(pc.frustum_planes[i].xyz, c) + pc.frustum_planes[i].w < -r)
            return false;
    }
    return true;
}

void main() {
    uint tid = gl_LocalInvocationID.x;
    uint blk_id = gl_WorkGroupID.x * 32u + tid;
    if (tid == 0u) s_survive_count = 0u;
    barrier();

    bool visible = false;
    if (blk_id < pc.num_blocks) {
        vec4 cr = bounds[blk_id].center_radius;
        visible = sphere_in_frustum(cr.xyz, cr.w);
    }

    uvec4 mask = subgroupBallot(visible);
    uint local_off = subgroupBallotExclusiveBitCount(mask);
    uint sg_cnt = subgroupBallotBitCount(mask);
    uint base = 0u;
    if (subgroupElect()) {
        base = atomicAdd(s_survive_count, sg_cnt);
    }
    base = subgroupBroadcastFirst(base);

    if (visible) {
        payload.block_ids[base + local_off] = blk_id;
    }
    barrier();

    if (tid == 0u) {
        EmitMeshTasksEXT(s_survive_count, 1u, 1u);
    }
}
