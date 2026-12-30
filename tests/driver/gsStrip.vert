#version 460
// gsTest: four vertices per cell (a quad as a 4-vertex strip); the cell comes from the vertex index
layout(location = 0) flat out uint value;
void main() {
  uint cell = uint(gl_VertexIndex) >> 2, corner = uint(gl_VertexIndex) & 3u;
  value = cell + 1u;
  vec2 p = vec2(corner & 1u, corner >> 1);
  gl_Position = vec4((vec2(cell % 8u, cell / 8u) + p) / 8.0 * 2.0 - 1.0, 0.0, 1.0);
}
