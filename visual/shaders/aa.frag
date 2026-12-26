#version 450

// Anti-aliasing resolve over the tonemapped (linear, [0,1]) image.
//   mode 1: FXAA 3.11 (single frame, edge-directed blur), stretched over
//           the output image in the same pass
//   mode 2: TAA (jittered samples accumulated into a reprojected history,
//           neighbourhood variance clipping against ghosting)
// primary = this frame, secondary = last frame's resolve, depth = scene depth.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"
#include "finite.glsl"
layout(set = 0, binding = 3) uniform sampler2D velocityMap;

// amounts: x mode; TAA: y history valid (0/1), z feedback (0..1)
//          FXAA: y film grain, z 1 when primary is sRGB encoded as the
//          output wants it (else the formats see to that), w frame counter
// primary's alpha: how bright each pixel looks (tonemap.frag)
// extra:   zw = 1 / history size (at least the scene's, at most the output's)

// ---------------------------------------------------------------- FXAA
vec3 fxaa(vec2 uv) {
    vec2 px = 1.0 / vec2(textureSize(primary, 0));
    vec4 middle = textureLod(primary, uv, 0.0);
    vec3 cM = middle.rgb;
    float lM = middle.a;
    float lN = textureLod(primary, uv + vec2(0.0, -px.y), 0.0).a;
    float lS = textureLod(primary, uv + vec2(0.0, px.y), 0.0).a;
    float lW = textureLod(primary, uv + vec2(-px.x, 0.0), 0.0).a;
    float lE = textureLod(primary, uv + vec2(px.x, 0.0), 0.0).a;
    float lMin = min(lM, min(min(lN, lS), min(lW, lE)));
    float lMax = max(lM, max(max(lN, lS), max(lW, lE)));
    float range = lMax - lMin;
    if (range < max(0.0312, lMax * 0.125))
        return cM;

    float lNW = textureLod(primary, uv + vec2(-px.x, -px.y), 0.0).a;
    float lNE = textureLod(primary, uv + vec2(px.x, -px.y), 0.0).a;
    float lSW = textureLod(primary, uv + vec2(-px.x, px.y), 0.0).a;
    float lSE = textureLod(primary, uv + vec2(px.x, px.y), 0.0).a;

    float lNS = lN + lS, lWE = lW + lE;
    float subpix;
    // Sub-pixel blend amount (FXAA 3.11 "quality" low-pass term).
    float lowPass = (lNS + lWE) * 2.0 + (lNW + lNE + lSW + lSE);
    lowPass = lowPass / 12.0;
    subpix = clamp(abs(lowPass - lM) / range, 0.0, 1.0);
    subpix = smoothstep(0.0, 1.0, subpix);
    subpix = subpix * subpix * 0.75;

    float edgeH = abs(-2.0 * lW + (lNW + lSW)) + abs(-2.0 * lM + (lN + lS)) * 2.0 + abs(-2.0 * lE + (lNE + lSE));
    float edgeV = abs(-2.0 * lN + (lNW + lNE)) + abs(-2.0 * lM + (lW + lE)) * 2.0 + abs(-2.0 * lS + (lSW + lSE));
    bool horizontal = edgeH >= edgeV;

    float stepLength = horizontal ? px.y : px.x;
    float l1 = horizontal ? lN : lW;
    float l2 = horizontal ? lS : lE;
    float g1 = l1 - lM, g2 = l2 - lM;
    bool steepest1 = abs(g1) >= abs(g2);
    float gradientScaled = 0.25 * max(abs(g1), abs(g2));
    float lAvg;
    if (steepest1) { stepLength = -stepLength; lAvg = 0.5 * (l1 + lM); }
    else { lAvg = 0.5 * (l2 + lM); }

    vec2 cuv = uv;
    if (horizontal) cuv.y += stepLength * 0.5; else cuv.x += stepLength * 0.5;
    vec2 off = horizontal ? vec2(px.x, 0.0) : vec2(0.0, px.y);
    vec2 uv1 = cuv - off, uv2 = cuv + off;
    float e1 = textureLod(primary, uv1, 0.0).a - lAvg;
    float e2 = textureLod(primary, uv2, 0.0).a - lAvg;
    bool r1 = abs(e1) >= gradientScaled, r2 = abs(e2) >= gradientScaled;
    if (!r1) uv1 -= off;
    if (!r2) uv2 += off;
    for (int i = 2; i < 12 && !(r1 && r2); ++i) {
        if (!r1) { e1 = textureLod(primary, uv1, 0.0).a - lAvg; r1 = abs(e1) >= gradientScaled; if (!r1) uv1 -= off * (i > 6 ? 1.5 : 1.0); }
        if (!r2) { e2 = textureLod(primary, uv2, 0.0).a - lAvg; r2 = abs(e2) >= gradientScaled; if (!r2) uv2 += off * (i > 6 ? 1.5 : 1.0); }
    }
    float d1 = horizontal ? (uv - uv1).x : (uv - uv1).y;
    float d2 = horizontal ? (uv2 - uv).x : (uv2 - uv).y;
    bool dir1 = d1 < d2;
    float dist = min(d1, d2);
    float span = d1 + d2;
    float pixelOffset = -dist / max(span, 1.0e-6) + 0.5;
    bool correct = ((dir1 ? e1 : e2) < 0.0) != (lM < lAvg);
    float finalOffset = correct ? pixelOffset : 0.0;
    finalOffset = max(finalOffset, subpix);
    vec2 finalUv = uv;
    if (horizontal) finalUv.y += finalOffset * stepLength; else finalUv.x += finalOffset * stepLength;
    return textureLod(primary, finalUv, 0.0).rgb;
}

// ----------------------------------------------------------------- TAA
// Catmull-Rom history fetch in 5 bilinear taps: keeps the accumulation
// sharp where plain bilinear would blur a little more every frame.
vec3 sampleHistory(vec2 uv) {
    vec2 size = 1.0 / cinematic.extra.zw;
    vec2 pos = uv * size;
    vec2 center = floor(pos - 0.5) + 0.5;
    vec2 f = pos - center;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 off12 = w2 / w12;
    vec2 uv0 = (center - 1.0) / size;
    vec2 uv3 = (center + 2.0) / size;
    vec2 uv12 = (center + off12) / size;
    vec3 c = textureLod(secondary, vec2(uv12.x, uv0.y), 0.0).rgb * (w12.x * w0.y)
           + textureLod(secondary, vec2(uv0.x, uv12.y), 0.0).rgb * (w0.x * w12.y)
           + textureLod(secondary, uv12, 0.0).rgb * (w12.x * w12.y)
           + textureLod(secondary, vec2(uv3.x, uv12.y), 0.0).rgb * (w3.x * w12.y)
           + textureLod(secondary, vec2(uv12.x, uv3.y), 0.0).rgb * (w12.x * w3.y);
    return max(c, vec3(0.0));
}

vec3 toYcc(vec3 c) { return vec3(dot(c, vec3(0.25, 0.5, 0.25)), dot(c, vec3(0.5, 0.0, -0.5)), dot(c, vec3(-0.25, 0.5, -0.25))); }
vec3 fromYcc(vec3 y) { return vec3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }

vec3 clipToBox(vec3 center, vec3 extent, vec3 sample_) {
    vec3 v = sample_ - center;
    vec3 a = abs(v / max(extent, vec3(1.0e-5)));
    float m = max(a.x, max(a.y, a.z));
    return m > 1.0 ? center + v / m : sample_;
}

vec3 taa(vec2 uv) {
    vec2 px = 1.0 / vec2(textureSize(primary, 0));
    vec3 current = textureLod(primary, uv, 0.0).rgb;
    if (cinematic.amounts.y < 0.5)
        return current;

    // Closest depth in a 3x3 (scene-resolution taps): moving silhouettes
    // take the motion of the nearer surface instead of smearing the edge.
    vec2 dpx = 1.0 / vec2(textureSize(depth, 0));
    float d = 1.0;
    vec2 nearest = uv;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            vec2 at = uv + vec2(x, y) * dpx;
            float tap = textureLod(depth, at, 0.0).r;
            if (tap < d) {
                d = tap;
                nearest = at;
            }
        }

    vec4 clip = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    vec4 previous = cinematic.reprojection * clip;
    if (previous.w <= 1.0e-5)
        return current;
    vec2 pn = previous.xy / previous.w;
    vec2 prevUv = vec2(pn.x * 0.5 + 0.5, 0.5 - pn.y * 0.5);
    // A part that moved by itself says where it was.
    vec2 moved = textureLod(velocityMap, nearest, 0.0).rg;
    if (moved.x < 100.0)
        prevUv = uv - moved;
    if (any(lessThan(prevUv, vec2(0.0))) || any(greaterThan(prevUv, vec2(1.0))))
        return current;

    // Colour neighbourhood in YCoCg: mean +- gamma * stddev.
    vec3 m1 = vec3(0.0), m2 = vec3(0.0);
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            vec3 c = toYcc(textureLod(primary, uv + vec2(x, y) * px, 0.0).rgb);
            m1 += c; m2 += c * c;
        }
    m1 /= 9.0; m2 /= 9.0;
    vec3 sigma = sqrt(max(m2 - m1 * m1, vec3(0.0)));
    vec3 history = toYcc(sampleHistory(prevUv));
    vec3 clipped = clipToBox(m1, sigma * 1.25 + 0.002, history);

    // Less history where it had to be clipped or the surface moved a lot:
    // fast things trade a little shimmer for no trailing.
    vec2 velocityPx = (uv - prevUv) / cinematic.extra.zw;
    float speed = length(velocityPx);
    float clippedBy = length(clipped - history) / max(length(history), 1.0e-3);
    float feedback = cinematic.amounts.z;
    feedback *= 1.0 - clamp(speed * 0.08, 0.0, 0.6);
    feedback *= 1.0 - clamp(clippedBy * 2.0, 0.0, 0.7);
    // Anti-flicker: bright, high-contrast current samples count for less.
    float lumC = toYcc(current).x, lumH = clipped.x;
    float diff = abs(lumC - lumH) / max(max(lumC, lumH), 0.2);
    feedback *= mix(1.0, 0.7, clamp(diff, 0.0, 1.0));
    return mix(current, fromYcc(clipped), clamp(feedback, 0.0, 0.97));
}

#include "film_grain.glsl"

void main() {
    int mode = int(cinematic.amounts.x + 0.5);
    if (mode == 1) {
        // The grain goes on in display values, which an encoded picture is in.
        vec3 c = fxaa(vUv);
        bool encoded = cinematic.amounts.z > 0.5;
        c = filmGrainShown(encoded ? c : sqrt(c), gl_FragCoord.xy, cinematic.amounts.y, cinematic.amounts.w);
        outColor = vec4(encoded ? c : c * c, 1.0);
        return;
    }
    vec3 result = mode == 2 ? taa(vUv) : textureLod(primary, vUv, 0.0).rgb;
    // This picture is the next frame's history: nothing broken may enter it.
    outColor = vec4(finiteRadiance(result), 1.0);
}
