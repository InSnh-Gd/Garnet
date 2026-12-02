#version 460

layout(location = 0) in vec3 v_world_pos;
layout(location = 1) flat in uint v_cluster_id;

layout(push_constant) uniform PushConsts {
    mat4 mvp;
    vec4 frustum_planes[6];
    uint num_blocks;
    uint show_clusters;
    uint pad0;
    uint pad1;
} pc;

layout(location = 0) out vec4 out_color;

vec3 cluster_palette(uint id) {
    uint h = (id * 2654435761u) ^ (id >> 13u);
    return vec3(
        float((h >> 0u) & 255u),
        float((h >> 8u) & 255u),
        float((h >> 16u) & 255u)
    ) / 255.0 * 0.75 + 0.20;
}

void main() {
    // Zero-attribute geometry shading via screen-space derivatives of world position.
    vec3 n = normalize(cross(dFdx(v_world_pos), dFdy(v_world_pos)));
    vec3 l = normalize(vec3(0.55, 0.75, 0.35));
    float ndl = max(abs(dot(n, l)), 0.12);
    vec3 base = (pc.show_clusters != 0u) ? cluster_palette(v_cluster_id) : vec3(0.76, 0.80, 0.86);
    vec3 col = base * (0.20 + 0.80 * ndl);
    out_color = vec4(col, 1.0);
}
