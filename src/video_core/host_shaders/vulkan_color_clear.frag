// SPDX-License-Identifier: GPL-2.0-or-later

#version 460 core

layout (push_constant) uniform PushConstants {
    vec4 clear_color;
};

// One output per colour attachment, each at an explicit location: Metal can't place an output
// array at its colour attachments, and MoltenVK refuses the shader ("'color' attribute must be
// made explicit").
layout(location = 0) out vec4 color0;
layout(location = 1) out vec4 color1;
layout(location = 2) out vec4 color2;
layout(location = 3) out vec4 color3;
layout(location = 4) out vec4 color4;
layout(location = 5) out vec4 color5;
layout(location = 6) out vec4 color6;
layout(location = 7) out vec4 color7;

void main() {
    color0 = clear_color;
    color1 = clear_color;
    color2 = clear_color;
    color3 = clear_color;
    color4 = clear_color;
    color5 = clear_color;
    color6 = clear_color;
    color7 = clear_color;
}
