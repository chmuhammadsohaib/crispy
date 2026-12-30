#version 460
// gsTest: six vertices per cell for a triangle with adjacency: even ones are the cell's lower-left triangle, odd ones
// (the adjacent vertices) are far away, so drawing them shows as wrong pixels
layout(location = 0) flat out uint value;
void main() {
  uint cell = uint(gl_VertexIndex) / 6u, k = uint(gl_VertexIndex) % 6u;
  value = cell + 1u;
  vec2 corner = k == 0u ? vec2(0, 0) : k == 2u ? vec2(1, 0) : k == 4u ? vec2(0, 1) : vec2(-20, -20);
  gl_Position = vec4((vec2(cell % 8u, cell / 8u) + corner) / 8.0 * 2.0 - 1.0, 0.0, 1.0);
}
