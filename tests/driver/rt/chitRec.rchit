#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require
#include "common.glsl"
layout(location = 0) rayPayloadInEXT Payload payload;
layout(location = 1) rayPayloadEXT Payload secondary;
hitAttributeEXT vec2 bary;
layout(set = 0, binding = 0) uniform accelerationStructureEXT tlas;
// Per-record data after the 32-byte handle, indexed dynamically like DOOM Eternal's shaders
struct Material { uint id; uint pad[7]; };
layout(shaderRecordEXT, std430) buffer HitRecord { Material materials[1]; } hitRecord;
void main() {
  payload.a = vec4(1.0, gl_HitTEXT, float(gl_InstanceCustomIndexEXT), float(gl_PrimitiveID));
  payload.b = vec4(bary, gl_HitKindEXT == gl_HitKindFrontFacingTriangleEXT ? 1.0 : 0.0, float(gl_InstanceID));
  payload.c.w = float(hitRecord.materials[gl_PrimitiveID & 0u].id);
  if (payload.c.z == 1.0) {
    secondary.a = vec4(-5.0);
    traceRayEXT(tlas, gl_RayFlagsNoneEXT, 0xff, 0, 1, 0, vec3(10.0), 0.0, vec3(1, 0, 0), 100.0, 1);
    payload.c.y = secondary.a.x == 0.0 ? 99.0 : -99.0;
  }
}
