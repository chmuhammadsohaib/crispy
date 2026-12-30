#version 460
// One axis-aligned rectangle per 4-vertex strip, given in pixels of a 256x256 target (x, y, width, height); edges on
// pixel boundaries cover exactly width * height pixel centres.
layout(push_constant) uniform Rect { vec4 rect; } pc;
void main() {
  vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
  gl_Position = vec4((pc.rect.xy + corner * pc.rect.zw) / 128.0 - 1.0, 0.0, 1.0);
}
