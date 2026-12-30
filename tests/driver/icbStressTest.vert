#version 460
// icbStressTest: one pixel-sized quad per draw in a 64x64 grid; gl_InstanceIndex (firstInstance) is the
// cell, gl_VertexIndex / 4 must equal it too (vertexOffset = 4 * cell), else 0xFFFF marks a mixed-up draw.
layout(location = 0) flat out uint value;
void main() {
  uint cell = gl_InstanceIndex;
  uint corner = uint(gl_VertexIndex) & 3u;
  value = (uint(gl_VertexIndex) >> 2) == cell ? cell + 1u : 0xFFFFu;
  vec2 p = vec2(corner & 1u, corner >> 1);
  vec2 origin = vec2(cell % 64u, cell / 64u) / 64.0;
  gl_Position = vec4((origin + p / 64.0) * 2.0 - 1.0, 0.0, 1.0);
}
