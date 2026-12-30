#version 460
// gsTest: one point per cell of an 8x8 grid, carrying cell + 1
layout(location = 0) flat out uint value;
void main() {
  uint cell = uint(gl_VertexIndex);
  value = cell + 1u;
  gl_Position = vec4((vec2(cell % 8u, cell / 8u) + 0.5) / 8.0 * 2.0 - 1.0, 0.0, 1.0);
}
