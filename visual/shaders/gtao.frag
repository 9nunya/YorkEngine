#version 450

// Half resolution ambient occlusion from the scene depth (horizon-based,
// normal-oriented): how much nearby geometry hides the sky above each
// point. Out: r = occlusion, 0 open .. 1 fully enclosed.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outOcclusion;

#include "cinematic.glsl"
// cinematic.reprojection holds the inverse projection here; lens.z the
// projection's y focal scale; amounts.x the radius (m), amounts.y strength.

vec3 viewPosition(vec2 uv, float d) {
    vec4 p = cinematic.reprojection * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    return p.xyz / p.w;
}

vec3 viewPosition(vec2 uv) {
    return viewPosition(uv, textureLod(depth, uv, 0.0).r);
}

void main() {
    float d = textureLod(depth, vUv, 0.0).r;
    if (d >= 1.0) {
        outOcclusion = vec4(0.0);
        return;
    }
    vec2 texel = cinematic.extra.zw;
    // The projection is constant across the stencil. Reuse its unprojected
    // origin and depth column, then advance along one unprojected ray.
    vec4 rayOrigin = cinematic.reprojection * vec4(vUv.x * 2.0 - 1.0, 1.0 - vUv.y * 2.0, 0.0, 1.0);
    vec4 depthAxis = cinematic.reprojection[2];
    vec4 homogeneous = rayOrigin + depthAxis * d;
    vec3 P = homogeneous.xyz / homogeneous.w;
    float radius = cinematic.amounts.x;
    // The radius on screen, as a fraction of its height.
    float screenRadius = min(radius * cinematic.lens.z * 0.5 / max(-P.z, 0.01), 0.12);
    if (screenRadius < texel.y * 1.5) {
        outOcclusion = vec4(0.0);
        return;
    }
    // Normal from the depth: of each pair of neighbours, the nearer in
    // depth, so silhouettes do not bend it.
    vec3 right = viewPosition(vUv + vec2(texel.x, 0.0)) - P;
    vec3 left = P - viewPosition(vUv - vec2(texel.x, 0.0));
    vec3 down = viewPosition(vUv + vec2(0.0, texel.y)) - P;
    vec3 up = P - viewPosition(vUv - vec2(0.0, texel.y));
    vec3 dx = abs(right.z) < abs(left.z) ? right : left;
    vec3 dy = abs(down.z) < abs(up.z) ? down : up;
    vec3 N = normalize(cross(dy, dx));
    if (dot(N, -P) < 0.0)
        N = -N;

    vec2 scale = vec2(screenRadius / cinematic.sun.w, screenRadius);
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    float jitter = fract(noise * 7.13);
    const int directions = 6;
    const int steps = 5;
    float occlusion = 0.0;
    float inverseRadius2 = 1.0 / (radius * radius);
    float pixelStep = texel.y / screenRadius;
    // Rotate the jittered unit vector by 60 degrees between directions.
    float angle = noise * (6.2831853 / float(directions));
    vec2 direction = vec2(cos(angle), sin(angle));
    const mat2 turn = mat2(0.5, 0.8660254, -0.8660254, 0.5);
    for (int i = 0; i < directions; ++i) {
        vec2 radialStep = direction * scale;
        vec4 rayStep = 2.0 * (radialStep.x * cinematic.reprojection[0] - radialStep.y * cinematic.reprojection[1]);
        for (int j = 0; j < steps; ++j) {
            float t = (float(j) + jitter) / float(steps);
            t *= t;
            float stepFraction = t + pixelStep;
            vec2 uv = vUv + radialStep * stepFraction;
            if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
                break;
            float sampleDepth = textureLod(depth, uv, 0.0).r;
            vec4 samplePoint = rayOrigin + rayStep * stepFraction + depthAxis * sampleDepth;
            vec3 v = samplePoint.xyz / samplePoint.w - P;
            float distance2 = dot(v, v);
            float falloff = clamp(1.0 - distance2 * inverseRadius2, 0.0, 1.0);
            occlusion += max(dot(N, v) * inversesqrt(max(distance2, 1.0e-6)) - 0.08, 0.0) * falloff;
        }
        direction = turn * direction;
    }
    occlusion = clamp(occlusion / float(directions * steps) * 2.2, 0.0, 1.0);
    outOcclusion = vec4(occlusion, 0.0, 0.0, 1.0);
}
