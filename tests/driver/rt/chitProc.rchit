#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require
#include "common.glsl"
layout(location = 0) rayPayloadInEXT Payload payload;
hitAttributeEXT float attr;
void main() {
  payload.a = vec4(2.0, gl_HitTEXT, float(gl_InstanceCustomIndexEXT), float(gl_PrimitiveID));
  payload.b = vec4(attr, float(gl_HitKindEXT), 0.0, float(gl_InstanceID));
}
