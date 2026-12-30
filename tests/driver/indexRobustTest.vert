#version 450
// indexRobustTest: one point per index, all on the single pixel; the fragment shader counts the vertex index
layout(location = 0) flat out uint v;
void main() {
  v = uint(gl_VertexIndex);
  gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
  gl_PointSize = 1.0;
}
