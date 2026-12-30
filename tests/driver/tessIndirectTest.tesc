#version 460
layout(vertices = 4) out;
layout(location = 0) flat in uint value[];
layout(location = 0) flat out uint outValue[];
void main() {
  gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
  // Every control point must belong to the same cell
  bool same = value[0] == value[1] && value[0] == value[2] && value[0] == value[3];
  outValue[gl_InvocationID] = same ? value[gl_InvocationID] : 9999u;
  if (gl_InvocationID == 0) {
    gl_TessLevelOuter[0] = gl_TessLevelOuter[1] = gl_TessLevelOuter[2] = gl_TessLevelOuter[3] = 3.0;
    gl_TessLevelInner[0] = gl_TessLevelInner[1] = 3.0;
  }
}
