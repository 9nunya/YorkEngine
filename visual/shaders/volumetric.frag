#version 450

// Height fog lit by the shadow-casting light (sun shafts) and the sky,
// ray marched at half resolution against the scene depth.
// rgb: light scattered toward the camera, a: transmittance.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outFog;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"
#include "screen.glsl"
#include "finite.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;
#include "lamp_shadow.glsl"
layout(set = 1, binding = 0) uniform sampler2D sceneDepth;
// The previous frame's fog buffer (the other slot), reprojected and blended
// so a 16-step march denoises over time instead of shimmering.
layout(set = 1, binding = 6) uniform sampler2D fogHistory;

layout(push_constant) uniform Volumetric {
    // xy: 1 / target size, z: frame counter, w: history reset (1 = no blend).
    vec4 params;
    // Previous frame's world->clip matrix, to reproject the history.
    mat4 reproj;
} volumetric;

const float kFogPi = 3.14159265359;

// Where `world` sat on screen last frame (top-left origin uv, matching
// screenNdc), and whether that landed on screen.
vec2 reprojectUv(vec3 world, out bool onScreen) {
    vec4 clip = volumetric.reproj * vec4(world, 1.0);
    if (clip.w <= 0.0) { onScreen = false; return vec2(0.0); }
    vec2 ndc = clip.xy / clip.w;
    vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    onScreen = all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)));
    return uv;
}

float phaseHg(float cosTheta, float g) {
    float g2 = g * g;
    return (1.0 - g2) / (4.0 * kFogPi * pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1.0e-4), 1.5));
}

float fogDensity(float y) {
    return ubo.fog.x * exp(-ubo.fog.y * max(y - ubo.fog.z, 0.0));
}

float shadowAt(vec4 clip) {
    vec3 ndc = clip.xyz / clip.w;
    if (ndc.z < 0.0 || ndc.z > 1.0 || any(greaterThan(abs(ndc.xy), vec2(1.0))))
        return 1.0;
    // Kept half a texel inside quadrant 3 so filtering never reads its neighbours.
    vec2 inset = vec2(1.0) / vec2(textureSize(shadowMap, 0));
    vec2 uv = shadowAtlasUv(3, clamp(vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5), inset, vec2(1.0) - inset));
    return ndc.z - 0.001 <= textureLod(shadowMap, uv, 0.0).r ? 1.0 : 0.0;
}

// Optical depth of the height fog from a to b (exact for exponential fog).
float opticalDepth(vec3 a, vec3 b) {
    float dy = b.y - a.y;
    float span = distance(a, b);
    float k = ubo.fog.y;
    float ya = max(a.y - ubo.fog.z, 0.0);
    if (abs(dy) < 1.0e-3 || k < 1.0e-6)
        return fogDensity(a.y) * span;
    float yb = max(b.y - ubo.fog.z, 0.0);
    return ubo.fog.x * span * (exp(-k * ya) - exp(-k * yb)) / (k * (yb - ya) + 1.0e-6);
}

// The air itself between the camera and a surface: Rayleigh and Mie
// extinction near the ground, in-scattering the colour of the sky toward
// the horizon in that direction. Distant hills turn blue-grey and fade
// into the sky the way they do outdoors.
vec4 aerialPerspective(vec3 dir, float distance, vec3 camera) {
    if (distance >= 1.0e5)
        return vec4(0.0, 0.0, 0.0, 1.0);
    float height = max(camera.y + dir.y * distance * 0.5, 0.0) + 2.0;
    vec3 extinction = vec3(5.802e-6, 13.558e-6, 33.1e-6) * ubo.atmosphere.x * exp(-height / 8000.0)
                    + vec3(4.4e-6) * ubo.atmosphere.y * exp(-height / 1200.0);
    vec3 transmittance = exp(-extinction * distance);
    // The sky's colour just above the horizon in this direction already holds
    // everything a long path of air scatters toward the eye.
    vec3 horizon = normalize(vec3(dir.x, max(dir.y, 0.02), dir.z));
    vec3 skyColour = textureLod(skyMap, skyMapUv(horizon), 1.0).rgb;
    vec3 inscatter = skyColour * (1.0 - transmittance);
    return vec4(inscatter, dot(transmittance, vec3(0.2126, 0.7152, 0.0722)));
}

// The haze every point and spot light hangs in, along the view ray out to
// `reach`. A lamp's glow piles up where the ray passes nearest to it, so the
// samples are spread evenly by angle as seen from the lamp (Kulla and
// Fajardo's equiangular sampling) instead of along the ray: few are needed.
vec3 lampHaze(vec3 camera, vec3 dir, float reach, float jitter) {
    const int samples = 3;
    vec3 sum = vec3(0.0);
    for (uint index = 0u; index < ubo.counts.x; ++index) {
        LightData light = ubo.lights[index];
        uint kind = uint(max(light.positionType.w, 0.0) + 0.5);
        float range = light.directionRange.w > 0.0 ? light.directionRange.w : 60.0;
        if (kind == 0u || light.colorIntensity.a <= 0.0)
            continue;
        vec3 toLamp = light.positionType.xyz - camera;
        float along = dot(toLamp, dir);
        float miss2 = max(dot(toLamp, toLamp) - along * along, 0.0);
        if (miss2 >= range * range)
            continue;
        float halfChord = sqrt(range * range - miss2);
        float near = max(along - halfChord, 0.0);
        float far = min(along + halfChord, reach);
        if (far <= near)
            continue;
        float miss = max(sqrt(miss2), 0.06);
        float thetaNear = atan(near - along, miss);
        float thetaFar = atan(far - along, miss);
        float total = 0.0;
        for (int i = 0; i < samples; ++i) {
            float theta = mix(thetaNear, thetaFar, (float(i) + jitter) / float(samples));
            float t = clamp(along + miss * tan(theta), near, far);
            vec3 p = camera + dir * t;
            vec3 fromLamp = p - light.positionType.xyz;
            float distance2 = max(dot(fromLamp, fromLamp), miss * miss);
            float away = sqrt(distance2);
            vec3 beam = fromLamp / away;
            float fade = clamp(1.0 - away / range, 0.0, 1.0);
            float cone = kind == 2u
                ? smoothstep(light.spotAndShadow.y, light.spotAndShadow.x, dot(beam, normalize(light.directionRange.xyz)))
                : 1.0;
            if (cone <= 0.0)
                continue;
            float density = fogDensity(p.y);
            // 1 / distance2 of the lamp's falloff cancels against the
            // sampling density, miss / (angle * distance2).
            total += fade * fade * cone * density * exp(-density * t) * phaseHg(dot(-beam, dir), 0.35)
                   * lampShadowTap(light, p);
        }
        sum += light.colorIntensity.rgb * light.colorIntensity.a * total * (thetaFar - thetaNear)
             / (miss * float(samples));
    }
    return sum;
}

void main() {
    vec2 screenUv = gl_FragCoord.xy * volumetric.params.xy;
    float depth = textureLod(sceneDepth, screenUv, 0.0).r;
    vec3 camera = ubo.cameraPosition.xyz;
    vec3 dir = viewRay(screenUv);
    float sceneDistance = depth < 1.0 ? distance(worldFromDepth(screenUv, depth), camera) : 1.0e6;
    vec4 air = aerialPerspective(dir, sceneDistance, camera);
    if (ubo.fog.x <= 0.0) {
        outFog = air;
        return;
    }
    float marchDistance = min(sceneDistance, ubo.cloudExtra.w);

    vec3 lightDir = vec3(0.0, 1.0, 0.0);
    vec3 lightRadiance = vec3(0.0);
    if (ubo.counts.y != 0u) {
        LightData light = ubo.lights[ubo.counts.y - 1u];
        lightDir = normalize(light.directionRange.xyz);
        lightRadiance = light.colorIntensity.rgb * light.colorIntensity.a;
    }
    float maxMip = max(float(textureQueryLevels(skyMap)) - 2.0, 0.0);
    vec3 ambient = textureLod(skyMap, skyMapUv(vec3(0.0, 1.0, 0.0)), maxMip).rgb * kFogPi * ubo.atmosphere.w;
    float phase = phaseHg(dot(dir, lightDir), ubo.fog.w);
    vec3 albedo = ubo.fogAlbedo.rgb;
    float shafts = ubo.fogAlbedo.a;

    // Half the full-resolution step count: the per-pixel dither rotated each
    // frame plus the temporal blend below recover the smoothness.
    const int steps = 16;
    float stepSize = marchDistance / float(steps);
    float jitter = interleavedGradientNoise(gl_FragCoord.xy, volumetric.params.z);
    // Projection is linear in homogeneous coordinates. Transform the ray
    // once instead of projecting 16 world positions per fog pixel. Only
    // sunlight varies along the ray, so integrate its scalar visibility.
    vec3 rayStep = dir * stepSize;
    vec4 lightOrigin = ubo.lightViewProj * vec4(camera, 1.0);
    vec4 lightStep = ubo.lightViewProj * vec4(rayStep, 0.0);
    bool shadows = ubo.counts.y != 0u && shafts > 0.0;
    float sunWeight = 0.0;
    float transmittance = 1.0;
    for (int i = 0; i < steps; ++i) {
        float t = float(i) + jitter;
        float density = fogDensity(camera.y + rayStep.y * t);
        if (density <= 1.0e-7)
            continue;
        float stepTransmittance = exp(-density * stepSize);
        if (shadows)
            sunWeight += transmittance * (1.0 - stepTransmittance) * shadowAt(lightOrigin + lightStep * t);
        transmittance *= stepTransmittance;
    }
    vec3 scattered = albedo * (lightRadiance * (sunWeight * phase * shafts)
                                + ambient * ((1.0 - transmittance) / (4.0 * kFogPi)));
    if (ubo.cloudColor.a > 0.0)
        scattered += albedo * ubo.cloudColor.a * lampHaze(camera, dir, marchDistance, jitter);
    // Air thick enough to glow more also hides more: without this a far lamp
    // or a lit window shone through the haze as if there were none.
    if (ubo.cloudColor.a > 1.0)
        transmittance *= exp(-(ubo.cloudColor.a - 1.0) * opticalDepth(camera, camera + dir * marchDistance));

    // Beyond the marched range: the rest of the fog to the surface (or to a
    // far horizon), unshadowed, in closed form.
    if (sceneDistance > marchDistance) {
        vec3 a = camera + dir * marchDistance;
        vec3 b = camera + dir * min(sceneDistance, 40000.0);
        float tail = opticalDepth(a, b);
        float tailTransmittance = exp(-tail);
        vec3 inscatter = albedo * (lightRadiance * phase + ambient / (4.0 * kFogPi));
        scattered += transmittance * inscatter * (1.0 - tailTransmittance);
        transmittance *= tailTransmittance;
    }
    // The air beyond the fog's own scattering: dimmed by the fog in front.
    vec4 current = vec4(scattered + air.rgb * transmittance, transmittance * air.a);
    if (!isFinite(current))
        current = vec4(0.0, 0.0, 0.0, 1.0);

    // Temporal blend: reproject this pixel's surface (or a far point for the
    // sky) into last frame's fog and fold a little of this frame's march in.
    // On a reset, or where the reprojected value disagrees sharply with this
    // frame (a disocclusion at a moving silhouette), take the fresh march so
    // stale fog does not smear.
    bool reset = volumetric.params.w > 0.5;
    vec3 surface = depth < 1.0 ? worldFromDepth(screenUv, depth) : camera + dir * 40000.0;
    bool onScreen;
    vec2 prevUv = reprojectUv(surface, onScreen);
    if (!reset && onScreen) {
        vec4 history = texture(fogHistory, prevUv);
        // Relative where it is bright, or a lamp's glow would never settle.
        float disagree = distance(history.rgb, current.rgb) / (1.0 + max(history.g, current.g))
                       + abs(history.a - current.a);
        float weight = disagree > 0.3 ? 1.0 : 0.15;
        // A bad value in the history would otherwise stay, and creep outward.
        outFog = isFinite(history) ? mix(history, current, weight) : current;
    } else {
        outFog = current;
    }
}
