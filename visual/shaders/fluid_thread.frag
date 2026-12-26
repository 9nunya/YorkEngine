#version 450

// A length of a liquid thread (fluid_thread.vert): where the view ray passes
// nearest the line from A to B, the body's radius there says whether it is
// met, how deep it is and how it faces. Lit like every liquid
// (fluid_shading.glsl), with the depth it really has. Its outline is
// antialiased, and a thread thinner than a pixel is drawn a pixel wide in
// the share it covers, so a fine one stays a fine unbroken line far away.
layout(location = 0) in vec3 vRay;
layout(location = 1) flat in vec4 vA;
layout(location = 2) flat in vec4 vB;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;

#include "lighting.glsl"
#include "fluid_constants.glsl"
#include "fluid_shading.glsl"

float depthAtDistance(float forward) {
    return (ubo.projection[3][2] - ubo.projection[2][2] * forward) / forward;
}

// Where a ray first meets the round cone from A to B (two balls and what a
// tight skin round them adds): distance along it, and the way out there.
// Exact at any angle, so lengths that share an end meet without a seam.
vec4 meet(vec3 from, vec3 ray, vec3 a, vec3 b, float ra, float rb) {
    vec3 ba = b - a, oa = from - a, ob = from - b;
    float rr = ra - rb;
    float m0 = dot(ba, ba), m1 = dot(ba, oa), m2 = dot(ba, ray), m3 = dot(ray, oa), m5 = dot(oa, oa);
    float m6 = dot(ob, ray), m7 = dot(ob, ob);
    float d2 = m0 - rr * rr;
    if (d2 > 0.0) {
        float k2 = d2 - m2 * m2, k1 = d2 * m3 - m1 * m2 + m2 * rr * ra;
        float k0 = d2 * m5 - m1 * m1 + m1 * rr * ra * 2.0 - m0 * ra * ra;
        float h = k1 * k1 - k0 * k2;
        if (h < 0.0)
            return vec4(-1.0e9);
        if (abs(k2) > 1.0e-5 * d2) {
            float t = (-sqrt(h) - k1) / k2;
            float y = m1 - ra * rr + t * m2;
            if (y > 0.0 && y < d2)
                return vec4(t, normalize(d2 * (oa + t * ray) - ba * y));
        }
    }
    vec4 hit = vec4(1.0e9);
    float h1 = m3 * m3 - m5 + ra * ra, h2 = m6 * m6 - m7 + rb * rb;
    if (h1 > 0.0)
        hit = vec4(-m3 - sqrt(h1), (oa + (-m3 - sqrt(h1)) * ray) / ra);
    if (h2 > 0.0 && -m6 - sqrt(h2) < hit.x)
        hit = vec4(-m6 - sqrt(h2), (ob + (-m6 - sqrt(h2)) * ray) / rb);
    return hit.x < 1.0e8 ? hit : vec4(-1.0e9);
}

void main() {
    vec3 ray = normalize(vRay);
    // How near the ray passes: what the edge is smoothed by.
    vec3 ab = vB.xyz - vA.xyz;
    float len2 = max(dot(ab, ab), 1.0e-12);
    float rd = dot(ray, ab), ra = dot(vA.xyz, ray), sa = dot(vA.xyz, ab);
    float denominator = len2 - rd * rd;
    float s = denominator > 1.0e-6 * len2 ? clamp((ra * rd - sa) / denominator, 0.0, 1.0) : 0.0;
    vec3 axis = vA.xyz + ab * s;
    float t = dot(axis, ray);
    vec3 away = ray * t - axis;
    float d = length(away);
    float radius = mix(vA.w, vB.w, s);
    float pixel = t * -ray.z / c.screen.z;
    // Thinner than a pixel: a pixel wide and as faint as it is thin.
    float drawn = max(radius, 0.6 * pixel);
    float cover = clamp((drawn - d) / pixel + 0.5, 0.0, 1.0) * min(radius / drawn, 1.0);
    float half_ = sqrt(max(drawn * drawn - d * d, 0.0));
    vec3 normal = normalize(away - ray * max(half_, 0.4 * drawn));
    float surface = t - half_;
    // (From beside it: a metre away the thickness of a thread is lost in the digits.)
    vec4 hit = radius > pixel ? meet(ray * t, ray, vA.xyz, vB.xyz, vA.w, vB.w) : vec4(-1.0e9);
    if (hit.x > -1.0e8) {
        surface = t + hit.x;
        normal = hit.yzw;
        cover = max(cover, 0.999);
    }
    if (cover <= 0.004)
        discard;
    float forward = surface * -ray.z;
    if (forward >= texelFetch(opaqueDistance, ivec2(gl_FragCoord.xy), 0).r + 0.002)
        discard;
    mat3 toWorld = transpose(mat3(ubo.view));
    // (At its very edge so thin a body mirrors what it lies on, not the open sky.)
    vec3 N = toWorld * normalize(normal - ray * 0.55);
    vec3 P = ubo.cameraPosition.xyz + toWorld * (ray * surface);
    vec3 V = -(toWorld * ray);
    float confidence = smoothstep(0.6, 3.0, drawn / pixel);
    float chord = 2.0 * half_ * 1.8 + 0.0006;
    outColor = vec4(shadeLiquid(gl_FragCoord.xy * c.screen.xy, P, N, V, forward, chord, confidence), cover);
    // The smoothed edge lies behind: the next length of the thread covers it.
    gl_FragDepth = depthAtDistance(max(forward + (cover < 0.99 ? 2.0 * drawn : 0.0), 1.0e-3));
}
