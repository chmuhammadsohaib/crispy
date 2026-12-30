#version 460
// drawCountTest: one quad per draw, in grid cell gl_InstanceIndex (the draw's firstInstance). The draws pass
// vertexOffset = 4 * cell, so gl_VertexIndex / 4 must equal the cell; a wrong base vertex shows as value 9999.
layout(location = 0) flat out uint value;
void main() {
  uint cell = gl_InstanceIndex;
  uint corner = uint(gl_VertexIndex) & 3u;
  value = (uint(gl_VertexIndex) >> 2) == cell ? cell + 1u : 9999u;
  vec2 p = vec2(corner & 1u, corner >> 1);
  vec2 origin = vec2(cell % 8u, cell / 8u) / 8.0;
  gl_Position = vec4((origin + p / 8.0) * 2.0 - 1.0, 0.0, 1.0);
}
