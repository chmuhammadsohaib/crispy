#version 460
// gsTest: each point becomes the lower-left triangle of its cell, and for even cells also the upper-right one, as
// separate strips (a runtime-dependent count: the dynamic indexed shape, strips separated by restarts)
layout(points) in;
layout(triangle_strip, max_vertices = 6) out;
layout(location = 0) flat in uint value[];
layout(location = 0) flat out uint outValue;
void emit(vec2 corner) {
  gl_Position = gl_in[0].gl_Position + vec4((corner - 0.5) * 2.0 / 8.0, 0.0, 0.0);
  outValue = value[0];
  EmitVertex();
}
void main() {
  emit(vec2(0, 0)); emit(vec2(1, 0)); emit(vec2(0, 1));
  EndPrimitive();
  if ((value[0] & 1u) == 1u) {  // value = cell + 1: even cells
    emit(vec2(1, 0)); emit(vec2(1, 1)); emit(vec2(0, 1));
    EndPrimitive();
  }
}
