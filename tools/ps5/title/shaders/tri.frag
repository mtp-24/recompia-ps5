#version 450
// The triangle's colour comes from a push constant, so the frames can change it and the check knows what to expect.
layout(push_constant) uniform Push { vec4 color; } push;
layout(location = 0) out vec4 out_color;
void main() {
    out_color = push.color;
}
