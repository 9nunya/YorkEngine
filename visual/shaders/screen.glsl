// Screen-space helpers shared by the full-screen scene passes. `screenUv`
// has a top-left origin (row 0 at the top of the image), matching how the
// scene was rasterized through its negative-height viewport.
vec2 screenNdc(vec2 screenUv) { return vec2(screenUv.x * 2.0 - 1.0, 1.0 - screenUv.y * 2.0); }

vec3 worldFromDepth(vec2 screenUv, float depth) {
    vec4 world = ubo.inverseViewProjection * vec4(screenNdc(screenUv), depth, 1.0);
    return world.xyz / world.w;
}

vec3 viewRay(vec2 screenUv) {
    return normalize(worldFromDepth(screenUv, 1.0) - ubo.cameraPosition.xyz);
}

// Interleaved gradient noise (Jimenez): cheap per-pixel dither for marches.
float interleavedGradientNoise(vec2 pixel, float frame) {
    pixel += 5.588238 * mod(frame, 64.0);
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}
