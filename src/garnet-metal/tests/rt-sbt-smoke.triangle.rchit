#version 460
#extension GL_EXT_ray_tracing : require

struct TrianglePayload {
    uint hit;
    float distance;
    uint primitive;
    uint geometry;
    uint instanceID;
    uint customIndex;
    vec2 barycentrics;
    uint frontFace;
};

layout(location = 0) rayPayloadInEXT TrianglePayload payload;
hitAttributeEXT vec2 coordinates;

void main() {
    payload = TrianglePayload(1, gl_HitTEXT, gl_PrimitiveID, gl_GeometryIndexEXT,
        gl_InstanceID, gl_InstanceCustomIndexEXT, coordinates, uint(gl_HitKindEXT == gl_HitKindFrontFacingTriangleEXT));
}
