#version 450

// The 2D overlay (types::UiVertex). Positions are UI pixels with a top-left
// origin; the viewport has a positive height, so +Y down needs no flip.
layout(location = 0) in vec2 inPosition;
layout(location = 1) in vec2 inUv;
layout(location = 2) in vec4 inColor;
layout(location = 3) in vec4 inShape;
layout(location = 4) in vec4 inParams;

layout(push_constant) uniform Ui {
    // x: framebuffer pixels per UI pixel, yz: 2 / framebuffer size,
    // w: 1 when the target stores sRGB (the blend happens in linear).
    vec4 transform;
} ui;

layout(location = 0) out vec2 vUv;
layout(location = 1) out vec4 vColor;
layout(location = 2) out vec4 vShape;
layout(location = 3) out vec4 vParams;

void main() {
    vUv = inUv;
    vColor = inColor;
    vShape = inShape;
    vParams = inParams;
    vec2 pixels = inPosition * ui.transform.x;
    gl_Position = vec4(pixels * ui.transform.yz - 1.0, 0.0, 1.0);
}
