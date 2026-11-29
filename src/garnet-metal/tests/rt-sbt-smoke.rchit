#version 460
#extension GL_EXT_ray_tracing : require

layout(shaderRecordEXT, std430) buffer Record { uint hitValue; } record;
layout(location = 0) rayPayloadInEXT uint hit;
hitAttributeEXT vec2 coordinates;

void main() { hit = record.hitValue + uint(coordinates.x * coordinates.y); }
