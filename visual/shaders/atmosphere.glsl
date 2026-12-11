// Physically based single-scattering atmosphere (Earth-like). Metres.
// Needs frame_uniforms.glsl for the Rayleigh/Mie scales and the sun.

#include "sky_map.glsl"

const float kPi = 3.14159265359;
const float kGroundRadius = 6360000.0;
const float kTopRadius = 6460000.0;
const vec3 kRayleighScattering = vec3(5.802e-6, 13.558e-6, 33.1e-6);
const float kRayleighHeight = 8000.0;
const float kMieScattering = 3.996e-6;
const float kMieExtinction = 4.40e-6;
const float kMieHeight = 1200.0;
const vec3 kOzoneAbsorption = vec3(0.650e-6, 1.881e-6, 0.085e-6);

// World y = 0 sits a little above sea level so a camera at the origin
// never starts underground.
float altitudeOf(vec3 worldPosition) { return max(worldPosition.y, 0.0) + 2.0; }
vec3 planetPosition(vec3 worldPosition) { return vec3(0.0, kGroundRadius + altitudeOf(worldPosition), 0.0); }

// Distance along `dir` from `origin` (planet centred) to a sphere, or -1.
float raySphere(vec3 origin, vec3 dir, float radius) {
    float b = dot(origin, dir);
    float c = dot(origin, origin) - radius * radius;
    float h = b * b - c;
    if (h < 0.0) return -1.0;
    h = sqrt(h);
    float t0 = -b - h;
    float t1 = -b + h;
    if (t1 < 0.0) return -1.0;
    return t0 > 0.0 ? t0 : t1;
}

float rayleighPhase(float cosTheta) { return 3.0 / (16.0 * kPi) * (1.0 + cosTheta * cosTheta); }

float hgPhase(float cosTheta, float g) {
    float g2 = g * g;
    return (1.0 - g2) / (4.0 * kPi * pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1.0e-4), 1.5));
}

// x Rayleigh density, y Mie density, z ozone density at a planet position.
vec3 mediumDensity(vec3 position) {
    float height = length(position) - kGroundRadius;
    return vec3(exp(-height / kRayleighHeight), exp(-height / kMieHeight),
                max(0.0, 1.0 - abs(height - 25000.0) / 15000.0));
}

vec3 extinctionOf(vec3 density) {
    return kRayleighScattering * ubo.atmosphere.x * density.x
         + vec3(kMieExtinction * ubo.atmosphere.y * density.y)
         + kOzoneAbsorption * density.z;
}

// Whether the planet hides `dir` from `position`: below the horizon. An
// angle test, not a ray hit, so points on the ground itself do not flicker
// between lit and occluded with rounding.
bool belowHorizon(vec3 position, vec3 dir) {
    float r = length(position);
    float ratio = kGroundRadius / r;
    float horizon = -sqrt(max(1.0 - ratio * ratio, 0.0));
    return dot(position, dir) / r < horizon;
}

// Transmittance from a planet position to the top of the atmosphere along dir
// (zero when the planet is in the way).
vec3 transmittanceToTop(vec3 position, vec3 dir) {
    if (belowHorizon(position, dir)) return vec3(0.0);
    float end = raySphere(position, dir, kTopRadius);
    if (end <= 0.0) return vec3(1.0);
    const int steps = 12;
    float stepSize = end / float(steps);
    vec3 opticalDepth = vec3(0.0);
    for (int i = 0; i < steps; ++i)
        opticalDepth += extinctionOf(mediumDensity(position + dir * (stepSize * (float(i) + 0.5))));
    return exp(-opticalDepth * stepSize);
}

// Sky radiance along `dir` from a planet position, lit by one light of
// `illuminance` from `lightDir`. Includes light reflected by the ground below
// the horizon and a cheap multiple-scattering term.
vec3 skyRadiance(vec3 origin, vec3 dir, vec3 lightDir, float illuminance) {
    if (illuminance <= 0.0) return vec3(0.0);
    float ground = raySphere(origin, dir, kGroundRadius);
    float top = raySphere(origin, dir, kTopRadius);
    float end = ground > 0.0 ? ground : top;
    if (end <= 0.0) return vec3(0.0);
    const int steps = 24;
    float stepSize = end / float(steps);
    float cosTheta = dot(dir, lightDir);
    float phaseR = rayleighPhase(cosTheta);
    float phaseM = hgPhase(cosTheta, ubo.atmosphere.z);
    vec3 transmittance = vec3(1.0);
    vec3 radiance = vec3(0.0);
    for (int i = 0; i < steps; ++i) {
        vec3 p = origin + dir * (stepSize * (float(i) + 0.5));
        vec3 density = mediumDensity(p);
        vec3 extinction = extinctionOf(density);
        vec3 sunTransmittance = transmittanceToTop(p, lightDir);
        vec3 scatterR = kRayleighScattering * ubo.atmosphere.x * density.x;
        float scatterM = kMieScattering * ubo.atmosphere.y * density.y;
        // Single scattering plus an isotropic multiple-scattering estimate.
        vec3 inscatter = (scatterR * phaseR + scatterM * phaseM) * sunTransmittance
                       + (scatterR + scatterM) * 0.07 * (sunTransmittance * 0.5 + 0.5) * max(lightDir.y + 0.2, 0.0);
        vec3 stepTransmittance = exp(-extinction * stepSize);
        // Energy-conserving integration over the step.
        radiance += transmittance * inscatter * (1.0 - stepTransmittance) / max(extinction, vec3(1.0e-9));
        transmittance *= stepTransmittance;
    }
    if (ground > 0.0) {
        vec3 normal = normalize(origin + dir * ground);
        // Measured a metre up, clear of the surface it lies on.
        vec3 hit = normal * (kGroundRadius + 1.0);
        float lit = max(dot(normal, lightDir), 0.0);
        radiance += transmittance * transmittanceToTop(hit, lightDir) * lit * ubo.groundAlbedo.rgb / kPi;
    }
    return radiance * illuminance;
}
