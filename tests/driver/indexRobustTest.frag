#version 450
layout(location = 0) flat in uint v;
layout(std430, set = 0, binding = 0) buffer Counts { uint counts[]; };
layout(location = 0) out vec4 o;
void main() {
  atomicAdd(counts[v & 0xffffu], 1u);
  o = vec4(1.0);
}
