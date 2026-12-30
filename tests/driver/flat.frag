#version 460
// flat: drawCountTest.frag with some fragment work, so the next pass's vertex work has something to overlap
layout(location = 0) flat in uint value;
layout(location = 0) out uint color;
void main() {
  float acc = gl_FragCoord.x * 0.001;
  for (int i = 0; i < 48; i++) acc = fract(sin(acc * 12.9898 + float(i)) * 43758.5453);
  color = value + (acc > 2.0 ? 1u : 0u);
}
