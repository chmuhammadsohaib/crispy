#version 460
layout(quads, equal_spacing, ccw) in;
layout(location = 0) flat in uint value[];
layout(location = 0) flat out uint outValue;
void main() {
  vec4 a = mix(gl_in[0].gl_Position, gl_in[1].gl_Position, gl_TessCoord.x);
  vec4 b = mix(gl_in[2].gl_Position, gl_in[3].gl_Position, gl_TessCoord.x);
  gl_Position = mix(a, b, gl_TessCoord.y);
  outValue = value[0] == value[3] ? value[0] : 9999u;
}
