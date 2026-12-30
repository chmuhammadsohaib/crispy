#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require
#include "common.glsl"
layout(location = 0) rayPayloadInEXT Payload payload;
layout(shaderRecordEXT, std430) buffer MissRecord { uint value; } missRecord;
void main() { payload.a = vec4(0.0, -1.0, -1.0, -1.0); payload.c.w = float(missRecord.value); }
