// Guards against non-finite radiance (a NaN or an infinity). Read from the
// bits: under Metal's fast maths isnan() is folded away, and
// min(NaN, 65000) is 65000, a blinding white that bloom, reflections and
// every pass with a history then spread over the screen.

bool isFinite(vec4 v) {
    const uvec4 exponent = uvec4(0x7f800000u);
    return !any(equal(floatBitsToUint(v) & exponent, exponent));
}

// `c`, or black where any part of it is not a number; never negative, and
// within what a half float holds.
vec3 finiteRadiance(vec3 c) {
    return isFinite(vec4(c, 0.0)) ? clamp(c, vec3(0.0), vec3(65000.0)) : vec3(0.0);
}
