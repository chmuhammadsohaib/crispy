#version 460
// Non-indexed draws: firstVertex = 4 * cell plays the part of vertexOffset.
layout(location = 0) flat out uint value;
void main() {
  uint cell = gl_InstanceIndex;
  uint corner = uint(gl_VertexIndex) & 3u;
  value = (uint(gl_VertexIndex) >> 2) == cell ? cell + 1u : 9999u;
  vec2 p = vec2(corner & 1u, corner >> 1);
  vec2 origin = vec2(cell % 8u, cell / 8u) / 8.0;
  gl_Position = vec4((origin + p / 8.0) * 2.0 - 1.0, 0.0, 1.0);
}
