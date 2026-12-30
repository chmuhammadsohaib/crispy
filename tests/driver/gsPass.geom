#version 460
// gsTest: passes triangles through; 9999 when a triangle mixes vertices of different cells (a broken restart)
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) flat in uint value[];
layout(location = 0) flat out uint outValue;
void main() {
  bool same = value[0] == value[1] && value[1] == value[2];
  for (int i = 0; i < 3; i++) {
    gl_Position = gl_in[i].gl_Position;
    outValue = same ? value[0] : 9999u;
    EmitVertex();
  }
}
