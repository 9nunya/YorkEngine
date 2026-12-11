#version 450

// The last scene pass: HDR radiance + bloom, exposed, ACES-tonemapped and
// encoded for the output image.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D hdrScene;
layout(set = 0, binding = 1) uniform sampler2D bloom;

layout(push_constant) uniform Tonemap {
    // x: exposure multiplier, y: bloom strength (0..1, a mix),
    // z: 1 when the output is UNORM and needs sRGB encoding here.
    vec4 params;
} tonemap;

vec3 toneMapAces(vec3 color) {
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return clamp((color * (a * color + b)) / (color * (c * color + d) + e), 0.0, 1.0);
}

vec3 encodeSrgb(vec3 color) {
    color = max(color, vec3(0.0));
    bvec3 low = lessThanEqual(color, vec3(0.0031308));
    return mix(1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055, color * 12.92, low);
}

void main() {
    vec3 scene = max(min(texture(hdrScene, vUv).rgb, vec3(65000.0)), vec3(0.0));
    vec3 glow = texture(bloom, vUv).rgb;
    vec3 color = mix(scene, glow, clamp(tonemap.params.y, 0.0, 1.0)) * tonemap.params.x;
    color = toneMapAces(color);
    outColor = vec4(tonemap.params.z > 0.5 ? encodeSrgb(color) : color, 1.0);
}
