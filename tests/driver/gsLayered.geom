#version 460
// gsTest: each point becomes a quad in each of 4 layers (one invocation per layer), carrying value + 1000 * layer
layout(points, invocations = 4) in;
layout(triangle_strip, max_vertices = 4) out;
layout(location = 0) flat in uint value[];
layout(location = 0) flat out uint outValue;
void main() {
  for (int i = 0; i < 4; i++) {
    vec2 corner = vec2(i & 1, i >> 1) - 0.5;
    gl_Position = gl_in[0].gl_Position + vec4(corner * 2.0 / 8.0, 0.0, 0.0);
    gl_Layer = gl_InvocationID;
    outValue = value[0] + 1000u * uint(gl_InvocationID);
    EmitVertex();
  }
}
