// Film grain, laid over the finished picture. Linear colour in and out; the
// grain is even in display brightness, strongest in the middle greys and
// gone in black and white, as in a scanned negative.

float grainHash(vec2 p) {
    vec3 q = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    q += dot(q, q.yzx + 33.33);
    return fract((q.x + q.y) * q.z);
}

// The same on a colour already as the screen shows it (about the 1 / 2.2 power).
vec3 filmGrainShown(vec3 shown, vec2 pixel, float amount, float frame) {
    if (amount <= 0.0)
        return shown;
    vec2 seed = vec2(mod(frame, 61.0) * 37.0, mod(frame, 53.0) * 59.0);
    // Clumps about a pixel and a half across, never quite on the pixel grid.
    vec2 p = pixel / 1.5 + seed;
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float noise = mix(mix(grainHash(i), grainHash(i + vec2(1.0, 0.0)), f.x),
                      mix(grainHash(i + vec2(0.0, 1.0)), grainHash(i + vec2(1.0, 1.0)), f.x), f.y) - 0.5;
    float grey = dot(shown, vec3(0.299, 0.587, 0.114));
    shown += noise * amount * 0.22 * smoothstep(0.0, 0.25, grey) * (1.0 - 0.8 * smoothstep(0.55, 1.0, grey));
    return clamp(shown, 0.0, 1.0);
}

vec3 filmGrain(vec3 color, vec2 pixel, float amount, float frame) {
    if (amount <= 0.0)
        return color;
    return pow(filmGrainShown(pow(clamp(color, 0.0, 1.0), vec3(1.0 / 2.2)), pixel, amount, frame), vec3(2.2));
}
