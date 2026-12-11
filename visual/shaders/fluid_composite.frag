#version 450

// The liquid's surface, shaded over the scene (fluid renderer). From the
// smoothed depth: the view position and a normal (from the nearer one-sided
// differences, so an edge does not bend it). Then, as light does in a
// liquid:
//   refraction    what is behind, seen through a surface bent by the normal
//                 (further the thicker the liquid)
//   absorption    Beer-Lambert: exp(-absorption * thickness) per channel, so
//                 blood is red where thin and nearly black where deep, water
//                 clear in a film and blue-green in a pool
//   scattering    a turbid liquid (blood) turns into its own lit colour as
//                 it deepens: 1 - exp(-scattering * thickness) of it
//   opacity       an opaque liquid (mud, paint) is lit diffusely throughout
//   reflection    Fresnel (Schlick) of the sky map along the reflected ray,
//                 blurred by roughness
//   sun           a GGX highlight
// and the edge fades out where the liquid thins to nothing.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D fluidDistance; // smoothed forward distance (m), 0 = none
layout(set = 0, binding = 1) uniform sampler2D thicknessMap;  // metres of liquid looked through
layout(set = 0, binding = 2) uniform sampler2D sceneColor;    // the scene so far (a copy)
layout(set = 0, binding = 3) uniform sampler2D sceneDepth;    // opaque depth
layout(set = 0, binding = 4) uniform sampler2D skyMap;

layout(push_constant) uniform Composite {
    vec4 projection;   // P[0][0], P[1][1], P[2][2], P[3][2]
    vec4 viewToWorld0; // columns of the camera rotation
    vec4 viewToWorld1;
    vec4 viewToWorld2;
    vec4 sun;          // xyz toward the sun (world), w illuminance
    vec4 sunColor;     // rgb tint, w sky light intensity (0: no sky map)
    vec4 absorption;   // rgb per metre, w opacity
    vec4 albedo;       // rgb (linear), w roughness
    vec4 params;       // x 1 / width, y 1 / height, z refraction, w reflectance (F0)
    vec4 ambient;      // rgb flat ambient light when there is no sky, w scattering per metre
    vec4 copied;       // the uv rectangle of the scene copied (xy min, zw max)
} c;

#include "sky_map.glsl"

const float kPi = 3.14159265359;

float forwardDepth(float d) {
    return -c.projection.w / (d + c.projection.z);
}

vec3 viewPosition(vec2 uv, float w) {
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3(ndc.x * w / c.projection.x, ndc.y * w / c.projection.y, -w);
}

// The derivative of the surface along `step` (uv), from whichever side is
// closer in depth (the other may be an edge or empty).
vec3 slope(vec2 uv, vec3 p, float w, vec2 step) {
    float wa = texture(fluidDistance, uv + step).r;
    float wb = texture(fluidDistance, uv - step).r;
    bool hasA = wa > 0.0;
    bool hasB = wb > 0.0;
    if (hasA && (!hasB || abs(wa - w) <= abs(wb - w)))
        return viewPosition(uv + step, wa) - p;
    if (hasB)
        return p - viewPosition(uv - step, wb);
    return vec3(0.0);
}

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

void main() {
    float w = texture(fluidDistance, vUv).r;
    if (w <= 0.0)
        discard;
    float thickness = texture(thicknessMap, vUv).r;
    vec3 p = viewPosition(vUv, w);
    vec3 ddx = slope(vUv, p, w, vec2(c.params.x, 0.0));
    vec3 ddy = slope(vUv, p, w, vec2(0.0, c.params.y));
    vec3 n = cross(ddx, ddy);
    vec3 toEye = normalize(-p);
    n = dot(n, n) > 1.0e-14 ? normalize(n) : toEye;
    if (dot(n, toEye) < 0.0)
        n = -n;

    mat3 viewToWorld = mat3(c.viewToWorld0.xyz, c.viewToWorld1.xyz, c.viewToWorld2.xyz);
    vec3 N = normalize(viewToWorld * n);
    vec3 V = normalize(viewToWorld * toEye);
    float NoV = clamp(dot(N, V), 1.0e-3, 1.0);
    float roughness = clamp(c.albedo.w, 0.02, 1.0);
    float opacity = clamp(c.absorption.w, 0.0, 1.0);

    // What is behind, bent by the surface (not onto anything in front of it).
    vec2 bend = vec2(n.x, -n.y) * c.params.z * min(thickness, 0.12);
    // Only the part of the scene round the liquid was copied.
    vec2 refractedUv = clamp(vUv + bend, c.copied.xy, c.copied.zw);
    if (forwardDepth(texture(sceneDepth, refractedUv).r) < w)
        refractedUv = vUv;
    vec3 behind = texture(sceneColor, refractedUv).rgb;
    vec3 transmitted = behind * exp(-c.absorption.rgb * thickness);

    // Light from the sky (the sky map, or flat ambient without one).
    bool hasSky = c.sunColor.w > 0.0;
    float maxMip = float(textureQueryLevels(skyMap) - 1);
    vec3 R = reflect(-V, N);
    vec3 skyReflected = hasSky
        ? textureLod(skyMap, skyMapUv(R), roughness * max(maxMip - 1.0, 0.0)).rgb * c.sunColor.w
        : c.ambient.rgb;
    vec3 skyDiffuse = hasSky
        ? textureLod(skyMap, skyMapUv(N), max(maxMip - 1.0, 0.0)).rgb * c.sunColor.w
        : c.ambient.rgb;

    vec3 L = normalize(c.sun.xyz);
    vec3 sunLight = c.sunColor.rgb * c.sun.w;
    float NoL = max(dot(N, L), 0.0);
    vec3 diffuse = c.albedo.rgb * (sunLight * NoL / kPi + skyDiffuse);
    float turbid = 1.0 - exp(-c.ambient.w * thickness);
    vec3 body = mix(transmitted, diffuse, max(opacity, turbid));

    float F0 = c.params.w;
    float fresnel = F0 + (1.0 - F0) * pow(1.0 - NoV, 5.0);
    vec3 H = normalize(V + L);
    float NoH = max(dot(N, H), 0.0);
    float VoH = max(dot(V, H), 0.0);
    float Fh = F0 + (1.0 - F0) * pow(1.0 - VoH, 5.0);
    vec3 specular = NoL > 0.0
        ? sunLight * (ggx(NoH, roughness) * smithG(NoV, NoL, roughness) * Fh / max(4.0 * NoV * NoL, 1.0e-4)) * NoL
        : vec3(0.0);

    vec3 color = body * (1.0 - fresnel) + skyReflected * fresnel + specular;
    // Thin to nothing at the edge: the liquid fades into what is behind.
    float edge = smoothstep(0.0, 0.003, thickness);
    vec3 scene = texture(sceneColor, vUv).rgb;
    outColor = vec4(mix(scene, color, edge), 1.0);
}
