#version 460
// gsTest: counts its invocations in a storage buffer (the geometry shader after it draws nothing)
layout(std430, set = 0, binding = 0) buffer Counter { uint count; };
layout(location = 0) flat out uint value;
void main() {
  atomicAdd(count, 1u);
  value = 1u;
  gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
}
