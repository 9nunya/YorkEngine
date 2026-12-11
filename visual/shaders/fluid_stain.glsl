// The outline and thickness of a liquid stain (fluid renderer's surface
// layer), grown from the stain's seed so no two are alike:
//   body        the pooled or splatted mark: an outline of seeded lobes and
//               finger-like bulges (domain-warped noise), stretched along a
//               slanted landing's travel, with crown spikes thrown forward
//               by a hard one
//   satellites  the droplets a hard landing throws ahead of it
//   runs        down a wall: rivulets wandering from the mark, each ending
//               in a bead
// in stain space: q.x across, q.y along the way the landing was going
// (metres from the stain's centre); `down` is down the surface there.

float stainHash11(float p) {
    p = fract(p * 0.1031);
    p *= p + 33.33;
    p *= p + p;
    return fract(p);
}

float stainHash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec4 stainHash41(float p) {
    vec4 p4 = fract(vec4(p) * vec4(0.1031, 0.1030, 0.0973, 0.1099));
    p4 += dot(p4, p4.wzxy + 33.33);
    return fract((p4.xxyz + p4.yzzw) * p4.zywx);
}

float stainNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(stainHash12(i), stainHash12(i + vec2(1.0, 0.0)), u.x),
               mix(stainHash12(i + vec2(0.0, 1.0)), stainHash12(i + vec2(1.0, 1.0)), u.x), u.y);
}

float stainFbm(vec2 p) {
    float sum = 0.0;
    float amplitude = 0.5;
    for (int i = 0; i < 4; ++i) {
        sum += stainNoise(p) * amplitude;
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + vec2(17.1, 9.2);
        amplitude *= 0.5;
    }
    return sum / 0.9375;
}

const float kStainPi = 3.14159265359;

// How far inside the mark the point is (metres, negative outside), and in
// `pool` 0 at its edge .. 1 at its middle (pools are deepest in the middle).
float stainBody(vec2 q, float radius, float elongation, float seed, float splash, out float pool) {
    vec2 offset = vec2(seed * 173.0, seed * 91.0);
    vec2 u = vec2(q.x, q.y / elongation) / radius;
    // A slanted landing piles up at its leading end (a teardrop).
    u.y -= 0.18 * (elongation - 1.0) / elongation;
    // The outline wanders: warp where the outline noise is read, so lobes
    // curl into each other instead of being bumps on a circle.
    vec2 warp = vec2(stainFbm(u * 1.1 + offset), stainFbm(u * 1.1 + offset + 5.2)) - 0.5;
    vec2 w = u + warp * 0.55;
    float r = length(w);
    vec2 dir = w / max(r, 1.0e-4);
    float lobes = (stainFbm(dir * 1.4 + offset * 1.3) - 0.5) * 0.85
                + (stainFbm(w * 3.2 + offset * 2.1) - 0.5) * 0.35;
    // Crown spikes: a hard landing's rim breaks into fingers, most of
    // them thrown on the way it was going.
    float angle = atan(dir.y, dir.x);
    float forward = clamp(dir.y * 0.5 + 0.5, 0.0, 1.0);
    float fingers = pow(stainNoise(vec2(angle * 6.0, seed * 40.0)), 5.0) * splash * (0.35 + 1.6 * forward * forward);
    float edge = max(1.0 + lobes + fingers, 0.3);
    pool = clamp(1.0 - r / edge, 0.0, 1.0);
    return (edge - r) * radius * min(elongation, 1.6) * 0.8;
}

// Inside the droplets a hard landing threw ahead (metres, negative outside).
float stainSatellites(vec2 q, float radius, float elongation, float seed, float splash) {
    float inside = -1.0e3;
    if (splash < 0.05)
        return inside;
    // Fewer, further and in a narrower cone the more slanted the landing.
    float cone = mix(1.4, 0.45, clamp((elongation - 1.0) / 1.5, 0.0, 1.0));
    for (int i = 0; i < 10; ++i) {
        vec4 h = stainHash41(seed * 311.0 + float(i) * 7.31);
        if (h.x > splash * 1.3)
            continue;
        float angle = (h.y - 0.5) * cone * kStainPi;
        vec2 flight = vec2(sin(angle), cos(angle));
        vec2 centre = flight * radius * elongation * (1.3 + 2.6 * h.z * (0.4 + splash));
        float size = radius * (0.05 + 0.13 * h.w * h.w);
        // Each lands slanted too: stretched along its own flight.
        vec2 d = q - centre;
        vec2 local = vec2(dot(d, vec2(flight.y, -flight.x)), dot(d, flight) / (1.0 + 1.5 * h.z));
        float wobble = (stainNoise(local / size * 1.3 + h.yz * 50.0) - 0.5) * 0.5;
        inside = max(inside, size * (1.0 + wobble) - length(local));
    }
    return inside;
}

// Inside the runs down a wall (metres, negative outside); `bead` 1 in the
// bead at a run's tip.
float stainRuns(vec2 q, vec2 down, float radius, float runLength, float seed, out float bead) {
    bead = 0.0;
    float inside = -1.0e3;
    if (runLength <= 0.0)
        return inside;
    vec2 side = vec2(-down.y, down.x);
    float width = clamp(radius * 0.3, 0.003, 0.012);
    float below = dot(q, down);
    float across = dot(q, side);
    // More streams the further it ran.
    int streams = 1 + int(stainHash11(seed * 53.0) * 2.0 * clamp(runLength / 0.12, 0.0, 1.0) + 0.5);
    for (int k = 0; k < 3; ++k) {
        if (k >= streams)
            break;
        vec4 h = stainHash41(seed * 97.0 + float(k) * 3.17);
        float length_ = runLength * (k == 0 ? 1.0 : 0.35 + 0.5 * h.x);
        float start = (h.y - 0.5) * radius * 1.1;
        float w = width * (k == 0 ? 1.0 : 0.55 + 0.35 * h.z);
        float y = clamp(below, 0.0, length_);
        // It wanders a little as it finds its way down.
        float path = start + (stainNoise(vec2(y * 9.0, h.w * 40.0)) - 0.5) * radius * 0.7
                   + sin(y * 31.0 + h.z * 6.0) * w * 0.35;
        // Thinning toward the tip, where the bead holds what is left.
        float wy = w * (0.85 + 0.3 * stainNoise(vec2(y * 40.0, h.x * 20.0))) * mix(1.0, 0.7, y / max(length_, 1.0e-4));
        float stream = below >= -radius * 0.2 && below <= length_ ? wy - abs(across - path) : -1.0e3;
        vec2 tip = vec2(path, length_);
        float b = w * 1.55 - length(vec2(across, below) - tip);
        inside = max(inside, max(stream, b));
        if (b > 0.0)
            bead = max(bead, clamp(b / (w * 0.8), 0.0, 1.0));
    }
    return inside;
}
