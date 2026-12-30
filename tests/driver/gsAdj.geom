#version 460
// gsTest: emits the triangle of a triangle-with-adjacency input (vertices 0, 2, 4); 9999 if the six inputs mix cells
layout(triangles_adjacency) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) flat in uint value[];
layout(location = 0) flat out uint outValue;
void main() {
  bool same = true;
  for (int i = 1; i < 6; i++) same = same && value[i] == value[0];
  for (int i = 0; i < 6; i += 2) {
    gl_Position = gl_in[i].gl_Position;
    outValue = same ? value[0] : 9999u;
    EmitVertex();
  }
}
