#version 450
// One triangle from gl_VertexIndex: no vertex buffer, no descriptor.
const vec2 corners[3] = vec2[](vec2(0.0, -0.6), vec2(0.6, 0.6), vec2(-0.6, 0.6));
void main() {
    gl_Position = vec4(corners[gl_VertexIndex], 0.0, 1.0);
}
