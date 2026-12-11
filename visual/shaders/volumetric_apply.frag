#version 450

// Applies the half-resolution fog over the scene: blended as
// scene * transmittance + scattered (src ONE, dst SRC_ALPHA).
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 1, binding = 4) uniform sampler2D fogLayer;

layout(push_constant) uniform Apply {
    vec4 params; // xy: 1 / target size
} apply;

void main() {
    outColor = textureLod(fogLayer, gl_FragCoord.xy * apply.params.xy, 0.0);
}
