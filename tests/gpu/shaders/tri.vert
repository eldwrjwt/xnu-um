#version 450
// SPDX-License-Identifier: BSD-2-Clause-Patent
layout(location = 0) in vec2 pos;
void main() { gl_Position = vec4(pos, 0.0, 1.0); }
