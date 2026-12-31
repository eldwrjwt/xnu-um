#version 450
// SPDX-License-Identifier: BSD-2-Clause-Patent
layout(push_constant) uniform PC { vec4 color; } pc;
layout(location = 0) out vec4 o;
void main() { o = pc.color; }
