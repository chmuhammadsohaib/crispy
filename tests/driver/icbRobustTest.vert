#version 460
#extension GL_ARB_shader_draw_parameters : require
// icbRobustTest: one 1-pixel quad per instance in a 256x256 grid. firstInstance = tag << 16 | cell; instance j paints
// cell + j. Indexed draws must arrive with gl_VertexIndex = 4 * cell + corner (whatever firstIndex and a possibly
// negative vertexOffset made it), non-indexed ones with gl_VertexIndex = 6 * cell + k. A wrong vertex shows as ~0u.
layout(constant_id = 0) const uint NONINDEXED = 0u;
layout(location = 0) flat out uint value;
void main() {
  uint base = uint(gl_BaseInstanceARB), first = base & 0xffffu, tag = base >> 16, vi = uint(gl_VertexIndex), corner;
  uint cell = first + uint(gl_InstanceIndex) - base;
  bool ok;
  if (NONINDEXED == 0u) {
    corner = vi & 3u;
    ok = (vi >> 2) == first;
  } else {
    uint k = vi - 6u * first;
    ok = vi >= 6u * first && k < 6u;
    corner = k == 0u ? 0u : k == 1u || k == 4u ? 1u : k == 2u || k == 3u ? 2u : 3u;
  }
  value = ok ? tag * 65536u + cell + 1u : ~0u;
  vec2 p = vec2(cell % 256u + (corner & 1u), cell / 256u + (corner >> 1)) / 256.0;
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
