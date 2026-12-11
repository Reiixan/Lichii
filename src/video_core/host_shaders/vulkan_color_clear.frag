// SPDX-License-Identifier: GPL-2.0-or-later

#version 460 core

layout (push_constant) uniform PushConstants {
    vec4 clear_color;
};

layout(location = 0) out vec4 color[8];

void main() {
    for (int i = 0; i < 8; ++i) {
        color[i] = clear_color;
    }
}
