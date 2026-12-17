#version 450

// Drawn where nothing else was (depth still 1): the sky's radiance, the
// sun and moon discs, stars, and the clouds in front of them.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "atmosphere.glsl"
#include "screen.glsl"

layout(set = 0, binding = 2) uniform sampler2D skyMap;
layout(set = 1, binding = 3) uniform sampler2D cloudLayer;

layout(push_constant) uniform Sky {
    // xy: 1 / target size.
    vec4 params;
} sky;

float hash(vec3 p) {
    p = fract(p * 0.3183099 + vec3(0.1, 0.2, 0.3));
    p *= 17.0;
    return fract(p.x * p.y * p.z * (p.x + p.y + p.z));
}

vec3 disc(vec3 dir, vec3 centre, float radius, out vec2 local, out bool inside) {
    vec3 right = normalize(abs(centre.y) > 0.99 ? cross(centre, vec3(1, 0, 0)) : cross(centre, vec3(0, 1, 0)));
    vec3 up = cross(right, centre);
    float scale = 1.0 / tan(radius);
    local = vec2(dot(dir, right), dot(dir, up)) * scale;
    inside = dot(dir, centre) > 0.0 && dot(local, local) < 1.0;
    return right;
}

void main() {
    vec2 screenUv = gl_FragCoord.xy * sky.params.xy;
    vec3 dir = viewRay(screenUv);
    vec3 origin = planetPosition(ubo.cameraPosition.xyz);
    vec3 radiance = textureLod(skyMap, skyMapUv(dir), 0.0).rgb;
    bool aboveGround = raySphere(origin, dir, kGroundRadius) < 0.0;
    vec3 viewTransmittance = aboveGround ? transmittanceToTop(origin, dir) : vec3(0.0);

    // Sun: limb-darkened disc with a soft edge. Its radiance is held well
    // below the physical value so bloom glows instead of whiting out.
    vec3 sunDir = normalize(ubo.sunDirection.xyz);
    vec2 local;
    bool inside;
    disc(dir, sunDir, ubo.sunColor.a, local, inside);
    float r2 = dot(local, local);
    if (inside) {
        float limb = 1.0 - 0.6 * (1.0 - sqrt(max(1.0 - r2, 0.0)));
        float edge = 1.0 - smoothstep(0.9, 1.0, sqrt(r2));
        radiance += ubo.sunDirection.w * 400.0 * ubo.sunColor.rgb * limb * edge * viewTransmittance;
    }
    // Glare around the disc: the bright corona the eye (and a lens) sees,
    // so the sun reads large and hot rather than as a small dot.
    float angle = acos(clamp(dot(dir, sunDir), -1.0, 1.0));
    float radius = max(ubo.sunColor.a, 1e-4);
    float glare = 5.0 * exp(-angle / (radius * 1.5)) + 0.35 * exp(-angle / (radius * 6.0)) + 0.03 * exp(-angle / (radius * 25.0));
    radiance += ubo.sunDirection.w * ubo.sunColor.rgb * glare * viewTransmittance;

    // Moon: a sphere lit by the sun, so its phase follows where the sun is.
    vec3 moonDir = normalize(ubo.moonDirection.xyz);
    vec3 right = disc(dir, moonDir, ubo.moonParams.x, local, inside);
    if (inside) {
        vec3 up = cross(right, moonDir);
        float z = sqrt(max(1.0 - dot(local, local), 0.0));
        vec3 normal = normalize(right * local.x + up * local.y - moonDir * z);
        float lit = max(dot(normal, sunDir), 0.0);
        // Maria: darker patches from coarse noise on the disc.
        float maria = 0.75 + 0.25 * hash(floor(vec3(local * 6.0, 1.0)));
        float earthshine = 0.015;
        float edge = 1.0 - smoothstep(0.92, 1.0, length(local));
        // Sunlit rock: bright against the night, faint against the day.
        radiance += (lit * maria + earthshine) * edge * ubo.moonDirection.w * 25.0 * viewTransmittance;
    }

    // Derivatives must run in uniform control flow. A rare star candidate
    // cannot rely on its quad neighbours taking the same branch.
    float skyPixel = length(fwidth(dir));
    // Stars: one candidate per small cell of directions, twinkling.
    if (ubo.moonParams.z > 0.0 && aboveGround) {
        vec3 cell = floor(dir * 300.0);
        float chance = hash(cell);
        if (chance > 0.996) {
            vec3 starDir = normalize((cell + 0.5 + (vec3(hash(cell + 1.3), hash(cell + 2.7), hash(cell + 4.1)) - 0.5) * 0.7) / 300.0);
            float shape = 1.0 - smoothstep(0.0, skyPixel * 1.5, distance(dir, starDir));
            float twinkle = 0.75 + 0.25 * sin(ubo.moonParams.w * (2.0 + 6.0 * hash(cell + 7.0)) + chance * 100.0);
            float brightness = pow(hash(cell + 9.0), 6.0) * 4.0 + 0.2;
            radiance += vec3(0.9, 0.95, 1.0) * shape * twinkle * brightness * ubo.moonParams.z * viewTransmittance;
        }
    }

    vec4 cloud = textureLod(cloudLayer, screenUv, 0.0);
    radiance = radiance * cloud.a + cloud.rgb;
    outColor = vec4(radiance, 1.0);
}
