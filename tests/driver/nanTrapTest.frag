#version 460
// nanTrapTest: nanTrapTest.comp's pattern as a fragment color output
layout(location = 0) out vec4 color;
layout(push_constant) uniform Push { float one; } pc;
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  vec4 v = ((p.x + p.y) & 3) == 0 ? vec4((pc.one - pc.one) / (pc.one - pc.one)) : ((p.x + p.y) & 3) == 1 ? vec4(pc.one / (pc.one - 1.0)) : vec4(pc.one);
  color = v;
}
