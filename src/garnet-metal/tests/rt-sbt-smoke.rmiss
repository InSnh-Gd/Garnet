#version 460
#extension GL_EXT_ray_tracing : require

layout(shaderRecordEXT, std430) buffer Record { uint missValue; } record;
layout(location = 0) rayPayloadInEXT uint hit;

void main() { hit = record.missValue; }
