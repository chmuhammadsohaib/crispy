#version 460
// gsTest: emits nothing
layout(points) in;
layout(points, max_vertices = 1) out;
layout(location = 0) flat in uint value[];
void main() {}
