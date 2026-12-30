#version 460
// gsTest: each point becomes a quad filling its cell (fixed output: a static shape)
layout(points) in;
layout(triangle_strip, max_vertices = 4) out;
layout(location = 0) flat in uint value[];
layout(location = 0) flat out uint outValue;
void main() {
  uint v = value[0] == uint(gl_PrimitiveIDIn) + 1u ? value[0] : 9999u;
  for (int i = 0; i < 4; i++) {
    vec2 corner = vec2(i & 1, i >> 1) - 0.5;
    gl_Position = gl_in[0].gl_Position + vec4(corner * 2.0 / 8.0, 0.0, 0.0);
    outValue = v;
    EmitVertex();
  }
}
