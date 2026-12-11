#version 450

// Volumetric clouds between two shells above the ground. Ray marched at
// quarter resolution and amortised over time: each frame only one pixel in
// every 4x4 block is freshly marched (a Bayer order rotated by the frame
// index); the other fifteen are reprojected from the previous frame's cloud
// buffer. Over sixteen frames every pixel is refreshed, so the per-frame
// march cost is about 1/16 of a full trace while the image stays sharp.
// rgb: light scattered toward the camera, a: transmittance.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outCloud;

#include "frame_uniforms.glsl"
#include "atmosphere.glsl"
#include "screen.glsl"

layout(set = 0, binding = 2) uniform sampler2D skyMap;
layout(set = 1, binding = 1) uniform sampler3D shapeNoise;
layout(set = 1, binding = 2) uniform sampler3D detailNoise;
// The previous frame's cloud buffer (the other slot), reprojected for the
// pixels that are not marched this frame.
layout(set = 1, binding = 5) uniform sampler2D cloudHistory;

layout(push_constant) uniform Clouds {
    // xy: 1 / target size, z: frame counter, w: history reset (1 = retrace all).
    vec4 params;
    // Previous frame's world->clip matrix, to reproject the history.
    mat4 reproj;
} clouds;

float remap(float value, float low, float high, float newLow, float newHigh) {
    return newLow + (value - low) / max(high - low, 1.0e-5) * (newHigh - newLow);
}

// Where `world` sat on screen last frame (top-left origin uv, matching
// screenNdc), and whether that landed on screen.
vec2 reprojectUv(vec3 world, out bool onScreen) {
    vec4 clip = clouds.reproj * vec4(world, 1.0);
    if (clip.w <= 0.0) { onScreen = false; return vec2(0.0); }
    vec2 ndc = clip.xy / clip.w;
    vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    onScreen = all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)));
    return uv;
}

// Bayer 4x4 refresh order: the value 0..15 at which this pixel is marched.
int bayer4x4(ivec2 p) {
    const int m[16] = int[16](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
    return m[(p.y & 3) * 4 + (p.x & 3)];
}

// Cumulus over the layer: a flat, sharp base, bulging sides and a rounded
// top whose height follows the weather (towering where it is stormy).
float heightProfile(float h, float tower) {
    float top = mix(0.45, 1.0, tower);
    float base = clamp(remap(h, 0.0, 0.06, 0.0, 1.0), 0.0, 1.0);
    float crown = clamp(remap(h, top * 0.55, top, 1.0, 0.0), 0.0, 1.0);
    return base * crown * crown * (3.0 - 2.0 * crown);
}

// Coarse weather: how much of the sky is covered here, and how tall.
vec2 weatherAt(vec3 p) {
    vec4 w = texture(shapeNoise, p / 76800.0 + 0.37);
    // Cover is (about) the fraction of sky covered: 0 clear, 0.5 half,
    // 1 overcast. Measured through the carving below, the coverage term
    // that gives it is this curve. The weather gathers clouds into fields
    // with clear gaps between.
    float c = clamp(ubo.clouds.x, 0.0, 1.0);
    float term = c < 0.25 ? mix(0.30, 0.40, c / 0.25)
               : c < 0.5  ? mix(0.40, 0.455, (c - 0.25) / 0.25)
               : c < 0.75 ? mix(0.455, 0.52, (c - 0.5) / 0.25)
                          : mix(0.52, 0.75, (c - 0.75) / 0.25);
    float cover = clamp(term + (w.g - 0.55) * 1.6, 0.0, 1.0) * smoothstep(0.0, 0.05, c);
    float tower = clamp((w.b - 0.45) * 2.0 + ubo.clouds.x * 0.5, 0.0, 1.0);
    return vec2(cover, tower);
}

float cloudDensity(vec3 world, float h, bool detailed) {
    vec3 p = world + vec3(ubo.cloudExtra.x, 0.0, ubo.cloudExtra.y);
    vec2 weather = weatherAt(p);
    // Cells a few km across: clouds come in fields of large cumulus.
    vec4 shape = texture(shapeNoise, p / 19200.0);
    float lowFrequency = shape.g * 0.625 + shape.b * 0.25 + shape.a * 0.125;
    float shapeFbm = remap(shape.r, lowFrequency - 1.0, 1.0, 0.0, 1.0);
    // Coverage carves the shape (Schneider): only the cores of the noise
    // survive light cover, so clouds are separate with crisp outlines.
    float shaped = shapeFbm * heightProfile(h, weather.y);
    float base = clamp(remap(shaped, 1.0 - weather.x, 1.0, 0.0, 1.0), 0.0, 1.0) * weather.x;
    if (base <= 0.0)
        return 0.0;
    if (detailed) {
        // Billows a few hundred metres across eat into the edges.
        vec3 detail = texture(detailNoise, p / 1200.0).rgb;
        float highFrequency = detail.r * 0.625 + detail.g * 0.25 + detail.b * 0.125;
        // Wispy at the base, cauliflower higher up.
        float erosion = mix(highFrequency, 1.0 - highFrequency, clamp(h * 5.0, 0.0, 1.0));
        base = clamp(remap(base, erosion * 0.45, 1.0, 0.0, 1.0), 0.0, 1.0);
    }
    return base * ubo.clouds.y * 3.0;
}

// Full march through the layer from `start` to `end` along `dir`. Called only
// for the one pixel per 4x4 block refreshed this frame (and for pixels whose
// history is unusable), so the step and light-tap counts are kept lean.
vec4 marchClouds(vec3 dir, vec3 camera, vec3 origin, float start, float end, float innerRadius) {
    // The brighter of sun and moon lights the clouds.
    bool night = ubo.sunDirection.y < -0.05;
    vec3 lightDir = normalize(night ? ubo.moonDirection.xyz : ubo.sunDirection.xyz);
    float illuminance = night ? ubo.moonDirection.w : ubo.sunDirection.w;
    vec3 entry = origin + dir * start;
    vec3 lightColor = illuminance * ubo.sunColor.rgb * transmittanceToTop(entry, lightDir);
    vec3 ambientSky = textureLod(skyMap, skyMapUv(vec3(0.0, 1.0, 0.0)), max(float(textureQueryLevels(skyMap)) - 2.0, 0.0)).rgb * kPi;

    float cosTheta = dot(dir, lightDir);
    // Phase depends on the view and light directions, not on the sample.
    vec4 scatterPhase;
    float phaseWidth = 1.0;
    for (int octave = 0; octave < 4; ++octave) {
        scatterPhase[octave] = mix(hgPhase(cosTheta, 0.8 * phaseWidth),
                                   hgPhase(cosTheta, -0.25 * phaseWidth), 0.25);
        phaseWidth *= 0.5;
    }
    // Sky light from above for the tops, light bounced off the ground for
    // the bases (which is why cloud bottoms are grey, not black).
    vec3 groundBounce = lightColor * max(lightDir.y, 0.0) * ubo.groundAlbedo.rgb / kPi + ambientSky * ubo.groundAlbedo.rgb * 0.25;

    // Fewer steps than a full-resolution trace: the temporal amortisation and
    // the empty-space skipping below keep this smooth at 48.
    const int steps = 48;
    float stepSize = (end - start) / float(steps);
    float jitter = interleavedGradientNoise(gl_FragCoord.xy, clouds.params.z);
    float t = start + stepSize * jitter;
    vec3 scattered = vec3(0.0);
    float transmittance = 1.0;
    const float extinctionPerDensity = 0.02;
    // Empty air is crossed in strides of three steps on the cheap shape
    // alone; on touching cloud the march steps back and goes fine.
    int empty = 0;
    // After stepping back, march fine at least to here before skipping again.
    float fineUntil = -1.0;
    for (int i = 0; i < steps * 2 && t < end && transmittance > 0.01; ++i) {
        vec3 planet = origin + dir * t;
        float h = clamp((length(planet) - innerRadius) / ubo.clouds.w, 0.0, 1.0);
        vec3 world = camera + dir * t;
        if (empty >= 2 && t > fineUntil) {
            if (cloudDensity(world, h, false) <= 0.0) {
                t += stepSize * 3.0;
                continue;
            }
            empty = 0;
            fineUntil = t + stepSize * 3.0;
            t = max(t - stepSize * 2.0, start);
            continue;
        }
        float density = cloudDensity(world, h, true);
        if (density <= 0.0) {
            ++empty;
            t += stepSize;
            continue;
        }
        empty = 0;
        // Light reaching this point: four samples toward the light, spaced
        // out further each time, through to the top of thick towers.
        float lightDepth = 0.0;
        float lightStep = ubo.clouds.w * 0.035;
        for (int j = 1; j <= 4; ++j) {
            float reach = lightStep * float(j * j) * 0.5;
            vec3 probe = world + lightDir * reach;
            float sampleH = clamp((length(planetPosition(probe)) - innerRadius) / ubo.clouds.w, 0.0, 1.0);
            lightDepth += cloudDensity(probe, sampleH, j <= 2) * lightStep * float(j);
        }
        float opticalLight = lightDepth * extinctionPerDensity * 1.4;
        // Multiple scattering as octaves (Wrenninge): each order sees less
        // extinction and a softer, less forward phase. Keeps shadowed
        // sides from going black and makes thick clouds bright.
        float scatter = 0.0;
        float a = 1.0, b = 1.0;
        for (int octave = 0; octave < 4; ++octave) {
            scatter += a * exp(-opticalLight * b) * scatterPhase[octave];
            a *= 0.5;
            b *= 0.3;
        }
        // "Powder": edges facing the light are a little darker (less light
        // has been scattered toward you there).
        float powder = mix(1.0, 1.0 - exp(-density * extinctionPerDensity * 600.0), 0.6);
        vec3 ambient = mix(groundBounce, ambientSky / kPi, smoothstep(0.0, 0.6, h));
        vec3 inscatter = (lightColor * scatter * powder * 4.0 + ambient * 0.7) * ubo.cloudColor.rgb;
        float extinction = density * extinctionPerDensity;
        float stepTransmittance = exp(-extinction * stepSize);
        // Energy-conserving integration over the step (Hillaire).
        scattered += transmittance * inscatter * (1.0 - stepTransmittance);
        transmittance *= stepTransmittance;
        t += stepSize;
    }

    // Distant clouds sink into the haze of the air in front of them.
    float fade = exp(-start / 30000.0);
    scattered *= fade;
    transmittance = mix(1.0, transmittance, fade);
    return vec4(scattered, transmittance);
}

void main() {
    if (ubo.cloudExtra.z < 0.5) {
        outCloud = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec2 screenUv = gl_FragCoord.xy * clouds.params.xy;
    vec3 dir = viewRay(screenUv);
    vec3 camera = ubo.cameraPosition.xyz;
    vec3 origin = planetPosition(camera);

    float innerRadius = kGroundRadius + ubo.clouds.z;
    float outerRadius = innerRadius + ubo.clouds.w;
    float altitude = length(origin);
    float start, end;
    if (altitude < innerRadius) {
        // Below the layer: from its base to its top, unless the ground is in the way.
        if (raySphere(origin, dir, kGroundRadius) > 0.0) { outCloud = vec4(0.0, 0.0, 0.0, 1.0); return; }
        start = raySphere(origin, dir, innerRadius);
        end = raySphere(origin, dir, outerRadius);
    } else if (altitude < outerRadius) {
        start = 0.0;
        float down = raySphere(origin, dir, innerRadius);
        float up = raySphere(origin, dir, outerRadius);
        end = down > 0.0 && dir.y < 0.0 ? down : up;
    } else {
        start = raySphere(origin, dir, outerRadius);
        end = raySphere(origin, dir, innerRadius);
        if (start < 0.0) { outCloud = vec4(0.0, 0.0, 0.0, 1.0); return; }
        if (end < 0.0) end = start + ubo.clouds.w;
    }
    const float maxDistance = 60000.0;
    if (start < 0.0 || start > maxDistance) { outCloud = vec4(0.0, 0.0, 0.0, 1.0); return; }
    end = min(end, start + 20000.0);

    // Reproject this pixel's cloud-entry world position (geometry only, so it
    // is cheap for every pixel) into last frame's screen to find its history.
    vec3 entryWorld = camera + dir * start;
    bool onScreen;
    vec2 prevUv = reprojectUv(entryWorld, onScreen);

    bool reset = clouds.params.w > 0.5;
    bool historyValid = onScreen && !reset;
    int activeIndex = int(clouds.params.z) & 15;
    bool marchThisPixel = (bayer4x4(ivec2(gl_FragCoord.xy)) == activeIndex);
    // March the block's refreshed pixel, and any pixel without usable history
    // (a reset or a disocclusion); reproject everything else from last frame.
    if (!reset && historyValid && !marchThisPixel) {
        outCloud = texture(cloudHistory, prevUv);
        return;
    }

    outCloud = marchClouds(dir, camera, origin, start, end, innerRadius);
}
