// SPDX-License-Identifier: GPL-2.0-or-later

#version 460 core

layout (location = 0) out vec2 frag_tex_coord;

layout (push_constant) uniform PushConstants {
    mat4 modelview_matrix;
    vec4 top_left;
    vec4 top_right;
    vec4 bottom_left;
};

void main() {
    vec2 xu = (gl_VertexIndex & 1) == 0 ? top_left.xz : top_right.xz;
    vec2 yv = (gl_VertexIndex & 2) == 0 ? top_left.yw : bottom_left.yw;
    gl_Position = modelview_matrix * vec4(xu.x, yv.x, 0.0, 1.0);
    frag_tex_coord = vec2(xu.y, yv.y);
}
