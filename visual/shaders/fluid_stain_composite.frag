#version 450

// A liquid's stains shaded onto the opaque scene (fluid renderer's surface
// layer), before the fog. The film image holds how much liquid lies on each
// pixel; the surface under it comes from the depth. Light in a film on a
// surface:
//   soaking       the surface under a wetting liquid darkens (water on stone)
//   absorption    light goes down through the film and back up: what is
//                 under it keeps exp(-absorption * 2 * thickness) per channel
//                 (thin blood red, a pool of it nearly black)
//   scattering    a turbid liquid shows its own lit albedo as it deepens
//   drying        toward the residue: a matte crust of DriedColor where it
//                 is thick, a tint where thin, no gloss
//   reflection    Fresnel of the sky off the film's surface, whose normal
//                 follows the film's thickness (a meniscus at every edge,
//                 domed beads), blurred by roughness; a GGX sun highlight,
//                 shadowed by the sun's shadow map like the scene
//   iridescence   a thin-film rainbow in the reflection (oil)
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "screen.glsl"
#include "sky_map.glsl"
#include "fluid_stain.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;
layout(set = 1, binding = 0) uniform sampler2D filmMap;
layout(set = 1, binding = 1) uniform sampler2D sceneColor; // the scene so far (a copy)
layout(set = 1, binding = 2) uniform sampler2D sceneDepth;

layout(push_constant) uniform Composite {
    vec4 absorption; // rgb per metre, w opacity
    vec4 albedo;     // rgb (linear), w roughness
    vec4 dried;      // rgb residue colour (linear), w wetting
    vec4 params;     // x 1 / width, y 1 / height, z reflectance (F0), w iridescence
    vec4 sun;        // xyz toward the sun (world), w illuminance
    vec4 sunColor;   // rgb tint, w sky light intensity (0: no sky map)
    vec4 ambient;    // rgb flat ambient without a sky, w scattering per metre
} c;

const float kPi = 3.14159265359;

float ggx(float NoH, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float d = NoH * NoH * (a2 - 1.0) + 1.0;
    return a2 / (kPi * d * d);
}

float smithG(float NoV, float NoL, float roughness) {
    float k = (roughness + 1.0) * (roughness + 1.0) / 8.0;
    return NoV / (NoV * (1.0 - k) + k) * NoL / (NoL * (1.0 - k) + k);
}

// The sun's shadow at a world point (the scene's cascades, four taps).
float sunShadow(vec3 world, vec3 normal) {
    if (ubo.counts.y == 0u)
        return 1.0;
    float rotation = interleavedGradientNoise(gl_FragCoord.xy, 0.0) * 6.2831853;
    float s = sin(rotation), co = cos(rotation);
    mat2 spin = mat2(co, s, -s, co);
    const vec2 kTaps[4] = vec2[](vec2(-0.840, -0.074), vec2(0.185, -0.893), vec2(0.962, -0.195), vec2(-0.203, 0.621));
    for (int cascade = 0; cascade < 4; ++cascade) {
        float texelWorld = ubo.cascadeParams[cascade].x;
        vec4 lightSpace = ubo.cascadeViewProj[cascade] * vec4(world + normal * texelWorld * 1.5, 1.0);
        vec3 ndc = lightSpace.xyz / lightSpace.w;
        if (ndc.z < 0.0 || ndc.z > 1.0 || any(greaterThan(abs(ndc.xy), vec2(0.97))))
            continue;
        vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        vec2 atlasTexel = 1.0 / vec2(textureSize(shadowMap, 0));
        float radiusTexels = clamp(0.06 / texelWorld, 1.5, 6.0);
        vec2 inset = atlasTexel * 2.0;
        float sum = 0.0;
        for (int i = 0; i < 4; ++i) {
            vec2 tap = clamp(uv + spin * kTaps[i] * radiusTexels * atlasTexel * 2.0, inset, vec2(1.0) - inset);
            sum += step(ndc.z - 0.00005, texture(shadowMap, shadowAtlasUv(cascade, tap)).r);
        }
        return sum / 4.0;
    }
    return 1.0;
}

vec3 worldAt(vec2 uv) {
    return worldFromDepth(uv, texture(sceneDepth, uv).r);
}

// The film's top surface one texel along `step`, relative to here: from
// whichever side lies on the same surface (closest in depth), so an edge of
// the geometry does not bend it.
vec3 surfaceSlope(vec2 uv, vec3 p, vec3 n, float t, vec2 step, float lift) {
    vec3 pa = worldAt(uv + step);
    vec3 pb = worldAt(uv - step);
    float ta = texture(filmMap, uv + step).r;
    float tb = texture(filmMap, uv - step).r;
    vec3 sa = pa + n * ta * lift;
    vec3 sb = pb + n * tb * lift;
    vec3 s = p + n * t * lift;
    return distance(pa, p) <= distance(pb, p) ? sa - s : s - sb;
}

// Light reflected by a film of `nanometres` (index 1.45) seen at `cosine`
// to its normal: the colours thin oil shows.
vec3 thinFilm(float nanometres, float cosine) {
    float sinT2 = (1.0 - cosine * cosine) / (1.45 * 1.45);
    float path = 2.0 * 1.45 * nanometres * sqrt(max(1.0 - sinT2, 0.0));
    vec3 phase = 2.0 * kPi * path / vec3(650.0, 532.0, 450.0);
    return 0.5 - 0.5 * cos(phase + kPi);
}

void main() {
    vec4 film = texture(filmMap, vUv);
    float t = film.r;
    float cover = clamp(film.b, 0.0, 1.0);
    // On coverage alone: a very thin film's edge may round to 0 in half floats.
    if (cover <= 0.001)
        discard;
    t = max(t, 1.0e-6);
    float dryness = clamp(film.g / t, 0.0, 1.0);

    vec3 p = worldAt(vUv);
    vec3 V = normalize(ubo.cameraPosition.xyz - p);
    // The surface under the film, then the film's own top.
    vec3 gx = worldAt(vUv + vec2(c.params.x, 0.0));
    vec3 gy = worldAt(vUv + vec2(0.0, c.params.y));
    vec3 ng = cross(gx - p, gy - p);
    ng = dot(ng, ng) > 1.0e-20 ? normalize(ng) : V;
    if (dot(ng, V) < 0.0)
        ng = -ng;
    // The meniscus is drawn a little steeper than it is, so it catches the
    // light at the scale a screen shows it.
    const float kLift = 1.5;
    vec3 sx = surfaceSlope(vUv, p, ng, t, vec2(c.params.x, 0.0), kLift);
    vec3 sy = surfaceSlope(vUv, p, ng, t, vec2(0.0, c.params.y), kLift);
    vec3 N = cross(sx, sy);
    N = dot(N, N) > 1.0e-20 ? normalize(N) : ng;
    if (dot(N, ng) < 0.0)
        N = -N;
    // A dry crust lies flat; wet liquid shows its meniscus.
    N = normalize(mix(N, ng, dryness * 0.8));

    float NoV = clamp(dot(N, V), 1.0e-3, 1.0);
    float roughness = clamp(mix(c.albedo.w, 0.65, dryness), 0.02, 1.0);
    float opacity = clamp(c.absorption.w, 0.0, 1.0);

    // Refraction: the surface under the film seen through its top (index
    // about 1.33 for every liquid here), bent where the top tilts (its
    // meniscus, its ripples). The view ray refracted at the top meets the
    // bed a film's depth down; that point is looked up in the scene copy.
    vec3 under = texture(sceneColor, vUv).rgb;
    if (dryness < 1.0) {
        vec3 bent = refract(-V, N, 1.0 / 1.33);
        vec3 straight = refract(-V, ng, 1.0 / 1.33);
        float down = max(-dot(bent, ng), 0.05);
        float downStraight = max(-dot(straight, ng), 0.05);
        // From the top of the film, a film's depth down to the bed.
        vec3 top = p + ng * t;
        vec3 shift = (top + bent * (t / down)) - (top + straight * (t / downStraight));
        vec4 clip = ubo.projection * ubo.view * vec4(p + shift * (1.0 - dryness), 1.0);
        if (clip.w > 0.0) {
            vec2 ndc = clip.xy / clip.w;
            vec2 bentUv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
            // Only where the bent ray lands on the film's own surface (not
            // past a pool's edge onto something nearer).
            if (abs(worldAt(bentUv).y - p.y) < 0.02 + 4.0 * t)
                under = texture(sceneColor, bentUv).rgb;
        }
    }
    vec3 soaked = under * (1.0 - 0.6 * c.dried.w * (1.0 - dryness));

    bool hasSky = c.sunColor.w > 0.0;
    float maxMip = float(textureQueryLevels(skyMap) - 1);
    vec3 skyDiffuse = hasSky ? textureLod(skyMap, skyMapUv(N), max(maxMip - 1.0, 0.0)).rgb * c.sunColor.w : c.ambient.rgb;
    vec3 L = normalize(c.sun.xyz);
    float NoL = max(dot(N, L), 0.0);
    float shadow = NoL > 0.0 ? sunShadow(p, ng) : 0.0;
    vec3 sunLight = c.sunColor.rgb * c.sun.w * shadow;
    vec3 lit = sunLight * max(dot(ng, L), 0.0) / kPi + skyDiffuse;

    // Wet: down through the film and back, turning into its own colour as
    // it deepens if it is turbid.
    vec3 transmitted = soaked * exp(-c.absorption.rgb * t * 2.0);
    float turbid = 1.0 - exp(-c.ambient.w * t);
    vec3 wet = mix(transmitted, c.albedo.rgb * lit, max(opacity, turbid));
    // Dry: a crust where it was thick, a stain where it was thin.
    float crust = smoothstep(0.0, 0.0007, t);
    vec3 tint = c.dried.rgb / max(max(c.dried.r, max(c.dried.g, c.dried.b)), 1.0e-4);
    vec3 dry = mix(under * mix(vec3(1.0), tint, 0.65), c.dried.rgb * lit, crust);
    vec3 body = mix(wet, dry, dryness);

    // Reflection off the film's surface.
    float gloss = 1.0 - 0.9 * dryness;
    float F0 = mix(c.params.z, 0.02, dryness);
    float fresnel = (F0 + (1.0 - F0) * pow(1.0 - NoV, 5.0)) * gloss;
    vec3 R = reflect(-V, N);
    vec3 sky = hasSky ? textureLod(skyMap, skyMapUv(R), roughness * max(maxMip - 1.0, 0.0)).rgb * c.sunColor.w
                      : c.ambient.rgb;
    if (c.params.w > 0.0) {
        // A slick of a few hundred nanometres, varying across it.
        // Swirled bands a few centimetres across, as a slick drifts.
        vec2 at = p.xz * 9.0 + p.y * 1.7;
        at += (vec2(stainFbm(at * 0.35), stainFbm(at * 0.35 + 7.3)) - 0.5) * 6.0;
        float nanometres = 200.0 + 900.0 * stainFbm(at);
        vec3 rainbow = thinFilm(nanometres, NoV);
        sky *= mix(vec3(1.0), rainbow * 1.4 + 0.15, c.params.w * 0.75);
        fresnel = mix(fresnel, max(fresnel, 0.06 * gloss), c.params.w);
    }
    vec3 H = normalize(V + L);
    float NoH = max(dot(N, H), 0.0);
    float VoH = max(dot(V, H), 0.0);
    float Fh = (F0 + (1.0 - F0) * pow(1.0 - VoH, 5.0)) * gloss;
    vec3 specular = NoL > 0.0
        ? sunLight * (ggx(NoH, roughness) * smithG(NoV, NoL, roughness) * Fh / max(4.0 * NoV * NoL, 1.0e-4)) * NoL
        : vec3(0.0);

    vec3 color = body * (1.0 - fresnel) + sky * fresnel + specular;
    outColor = vec4(mix(under, color, cover), 1.0);
}
