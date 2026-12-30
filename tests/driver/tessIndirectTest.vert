#version 460
// tessIndirectTest: one patch of 4 control points per cell of a 16x16 grid; the cell comes from the vertex index
layout(location = 0) flat out uint value;
void main() {
  uint cell = uint(gl_VertexIndex) >> 2, corner = uint(gl_VertexIndex) & 3u;
  value = cell + 1u;
  vec2 p = vec2(corner & 1u, corner >> 1);
  vec2 origin = vec2(cell % 16u, cell / 16u) / 16.0;
  gl_Position = vec4((origin + (0.1 + 0.8 * p) / 16.0) * 2.0 - 1.0, 0.0, 1.0);
}
