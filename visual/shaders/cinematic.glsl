// Shared by the cinematic post passes (sun rays, depth of field, motion
// blur). Each samples up to three images: `primary`, the scene `depth`
// (nearest), and `secondary`. Push constants carry the camera.
layout(set = 0, binding = 0) uniform sampler2D primary;
layout(set = 0, binding = 1) uniform sampler2D depth;
layout(set = 0, binding = 2) uniform sampler2D secondary;

layout(push_constant) uniform Cinematic {
    // This frame's clip position -> last frame's (motion blur).
    mat4 reprojection;
    // xy: sun position (uv), z: sun on screen (0..1), w: aspect (w / h).
    vec4 sun;
    // x, y: depth linearisation (distance = y / (depth + x)),
    // z: focus distance (m), w: in-focus radius (m).
    vec4 lens;
    // x: near blur, y: far blur, z: max blur radius (uv of height),
    // w: motion blur shutter (fraction of a frame).
    vec4 amounts;
    // x: sun ray strength, y: ray length (0..1), zw: 1 / target size.
    vec4 extra;
} cinematic;

float linearDistance(float d) {
    // perspectiveRH_ZO: lens.x = f / (n - f) ~ -1 and lens.y < 0, so the
    // denominator is negative across the depth range.
    return cinematic.lens.y / min(d + cinematic.lens.x, -1.0e-7);
}

// 0 (sharp) .. 1 (fully blurred) for a depth sample. A thin lens: the blur
// disc grows with the difference in 1 / distance (dioptres) from the
// focus, so with the focus far away the near scene stays sharp, and with
// it on a blade at your feet the whole meadow behind goes soft. The sharp
// zone is InFocusRadius either side of the focus.
float circleOfConfusion(float d) {
    float focus = max(cinematic.lens.z, 0.05);
    float distance = d >= 1.0 ? 1.0e6 : max(linearDistance(d), 0.01);
    float tolerance = 1.0 / focus - 1.0 / (focus + cinematic.lens.w);
    float dioptres = 1.0 / distance - 1.0 / focus;
    // Metres of "aperture": how many dioptres out of focus is full blur.
    const float aperture = 6.0;
    float amount = max(abs(dioptres) - tolerance, 0.0) * aperture;
    return clamp(amount * (dioptres > 0.0 ? cinematic.amounts.x : cinematic.amounts.y), 0.0, 1.0);
}
