#version 460
// icbPassTest: one pixel-sized quad per draw in a 256x256 grid. gl_InstanceIndex (firstInstance) carries the cell
// (low 16 bits) and the tag of the pass and frame that wrote the draw's arguments (high bits); gl_VertexIndex / 4
// must equal the cell (vertexOffset = 4 * cell), else 0xFFFFFFFF marks a mixed-up draw.
layout(location = 0) flat out uint value;
// Read through the driver's root table, as every real shader's descriptors and push constants are
layout(push_constant) uniform Push { uint key; };
void main() {
  uint inst = gl_InstanceIndex;
  uint cell = inst & 0xFFFFu, tag = inst >> 16;
  uint corner = uint(gl_VertexIndex) & 3u;
  value = (uint(gl_VertexIndex) >> 2) == cell ? (((tag + 1u) << 16) | cell) ^ key : 0xFFFFFFFFu;
  vec2 p = vec2(corner & 1u, corner >> 1);
  vec2 origin = vec2(cell % 256u, cell / 256u) / 256.0;
  gl_Position = vec4((origin + p / 256.0) * 2.0 - 1.0, 0.0, 1.0);
}
