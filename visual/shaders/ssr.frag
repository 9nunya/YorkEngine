#version 450

// Screen-space reflections, added onto the opaque scene after ambient
// occlusion and before the fog. Smooth surfaces reflect what is on screen;
// where the ray leaves the screen the sky map stands in, which the surface's
// image lighting already contains, so nothing is added there. The pass adds
// what the ray found less the sky light the surface already reflected: on a
// hit the pre-existing sky specular is replaced (and the sum may be negative
// per channel), on a miss it is left exactly as it was.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

// The scene as lit so far (a copy), the opaque depth, the surface the pass
// reflects in (rg octahedral normal, b roughness, a share of image light),
// and the sky map that stood in before this pass.
layout(set = 0, binding = 0) uniform sampler2D sceneColor;
layout(set = 0, binding = 1) uniform sampler2D depthMap;
layout(set = 0, binding = 2) uniform sampler2D surfaceMap;
layout(set = 0, binding = 3) uniform sampler2D skyMap;

layout(push_constant) uniform Reflection {
    vec4 projection;   // P[0][0], P[1][1], P[2][2], P[3][2]
    vec4 viewToWorld0; // columns of the camera rotation
    vec4 viewToWorld1;
    vec4 viewToWorld2;
    vec4 params;       // xy 1 / size, z frame, w sky light intensity
    vec4 params2;      // x strength, y max ray length (m)
} reflection;

#include "sky_map.glsl"

const int kMaxSteps = 48;

vec3 octDecode(vec2 e) {
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) *
               vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

// Forward distance (metres, along -Z) of a depth-buffer sample.
float forwardDepth(float d) {
    // perspectiveRH_ZO: z = P[3][2] / (-d - P[2][2]) is negative in front of
    // the camera.
    return -reflection.projection.w / (d + reflection.projection.z);
}

vec3 viewPosition(vec2 uv, float d) {
    float w = forwardDepth(d);
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3(ndc.x * w / reflection.projection.x,
                ndc.y * w / reflection.projection.y, -w);
}

// The uv of a view-space point, and its forward distance.
vec2 projectToUv(vec3 p, out float w) {
    w = -p.z;
    return vec2(0.5 + 0.5 * reflection.projection.x * p.x / w,
                0.5 - 0.5 * reflection.projection.y * p.y / w);
}

float interleavedGradientNoise(vec2 pixel, float frame) {
    pixel += 5.588238 * mod(frame, 64.0);
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

void main() {
    vec4 surface = textureLod(surfaceMap, vUv, 0.0);
    // Grass, unlit materials, and anything with no image light to replace.
    if (surface.a <= 0.0) {
        outColor = vec4(0.0);
        return;
    }
    float d = textureLod(depthMap, vUv, 0.0).r;
    if (d >= 1.0) {
        outColor = vec4(0.0);
        return;
    }

    vec3 N = octDecode(surface.rg);
    // The surface stores the world normal; the view basis turns it (and the
    // reflected ray) into the space the depth buffer lives in.
    vec3 Nv = vec3(dot(reflection.viewToWorld0.xyz, N),
                   dot(reflection.viewToWorld1.xyz, N),
                   dot(reflection.viewToWorld2.xyz, N));

    vec3 origin = viewPosition(vUv, d);
    vec3 incident = normalize(origin);
    if (dot(Nv, -incident) <= 0.0) {
        outColor = vec4(0.0);
        return;
    }
    vec3 ray = normalize(reflect(incident, Nv));

    float roughness = clamp(surface.b, 0.0, 1.0);
    vec3 worldRay = mat3(reflection.viewToWorld0.xyz, reflection.viewToWorld1.xyz,
                         reflection.viewToWorld2.xyz) * ray;
    // The same prefiltered sky sample standard.frag added to the ambient:
    // this is what the reflection replaces.
    float maxMip = float(textureQueryLevels(skyMap) - 1);
    vec3 sky = textureLod(skyMap, skyMapUv(worldRay), roughness * max(maxMip - 1.0, 0.0)).rgb;

    // Only as far as the ray stays in front of the near plane.
    float maxDistance = max(reflection.params2.y, 1.0);
    if (ray.z > 1.0e-5)
        maxDistance = min(maxDistance, (-0.05 - origin.z) / ray.z);
    vec3 end = origin + ray * maxDistance;
    float w0 = -origin.z;
    float w1 = -end.z;
    if (w1 <= 0.05) {
        outColor = vec4(0.0);
        return;
    }
    float unused;
    vec2 endUv = projectToUv(end, unused);

    // Leave the march where it leaves the screen; a ray that ends in sky has
    // no better answer than the sky light already there.
    vec2 delta = endUv - vUv;
    float exit = 1.0;
    if (delta.x > 1.0e-6)
        exit = min(exit, (1.0 - vUv.x) / delta.x);
    else if (delta.x < -1.0e-6)
        exit = min(exit, -vUv.x / delta.x);
    if (delta.y > 1.0e-6)
        exit = min(exit, (1.0 - vUv.y) / delta.y);
    else if (delta.y < -1.0e-6)
        exit = min(exit, -vUv.y / delta.y);
    if (exit <= 0.0) {
        outColor = vec4(0.0);
        return;
    }

    // A step every couple of pixels: enough resolution for edges without
    // marching the full screen at every raggedly grazing angle.
    float pixels = length(delta * exit / reflection.params.xy);
    int steps = int(clamp(pixels / 2.0, 8.0, float(kMaxSteps)));
    float jitter = interleavedGradientNoise(gl_FragCoord.xy, reflection.params.z);
    float invW0 = 1.0 / w0;
    float invW1 = 1.0 / w1;
    float previous = 0.0;

    for (int i = 0; i < steps; ++i) {
        float s = (float(i) + jitter) / float(steps) * exit;
        vec2 uv = mix(vUv, endUv, s);
        // Perspective-correct: 1 / w is linear in screen space.
        float w = 1.0 / mix(invW0, invW1, s);
        float sceneDepth = textureLod(depthMap, uv, 0.0).r;
        if (sceneDepth >= 1.0) {
            previous = s;
            continue;
        }
        float sceneW = forwardDepth(sceneDepth);
        float gap = w - sceneW;
        float bias = 0.02 + sceneW * 0.0015;
        float thickness = min(max(0.3, sceneW * 0.02), 4.0);
        if (gap > bias && gap < thickness) {
            // Refine the crossing between the last clear step and this one.
            float lo = previous;
            float hi = s;
            for (int r = 0; r < 5; ++r) {
                float mid = 0.5 * (lo + hi);
                float midScene = textureLod(depthMap, mix(vUv, endUv, mid), 0.0).r;
                float midW = 1.0 / mix(invW0, invW1, mid);
                if (midScene < 1.0 && midW - forwardDepth(midScene) > bias)
                    hi = mid;
                else
                    lo = mid;
            }
            vec2 hitUv = mix(vUv, endUv, hi);
            vec2 edge = smoothstep(vec2(0.0), vec2(0.02), hitUv) *
                        (1.0 - smoothstep(vec2(0.98), vec2(1.0), hitUv));
            float fade = edge.x * edge.y;
            // Sharp screen hits on rough surfaces look like smeared noise:
            // hand those pixels back to their prefiltered sky reflection.
            float smoothness = 1.0 - smoothstep(0.35, 0.75, roughness);
            float weight = surface.a * reflection.params.w *
                           clamp(reflection.params2.x, 0.0, 2.0) * smoothness * fade;
            vec3 hit = textureLod(sceneColor, hitUv, 0.0).rgb;
            outColor = vec4(weight * (hit - sky), 0.0);
            return;
        }
        previous = s;
    }
    // No hit: the sky light already on the surface stays as it is.
    outColor = vec4(0.0);
}
