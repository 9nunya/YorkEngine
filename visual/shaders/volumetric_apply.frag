#version 450

// Applies the half-resolution fog over the scene: blended as
// scene * transmittance + scattered (src ONE, dst SRC_ALPHA).
//
// Upsampled by depth, not plainly bilinearly: a half-resolution fog texel
// was marched to the depth of one of the four pixels it covers. Where
// something small and near (a spray droplet, a post's edge) stands in front
// of a far, hazy background, a plain bilinear tap hands that near pixel the
// background's long march (its haze, its dim transmittance): a white speck
// with a grey rim round every sub-pixel drop. Each of the four nearest fog
// texels is weighted by how close the depth it was marched to is to this
// pixel's; when none is close, the nearest one is rescaled to this pixel's
// path.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "screen.glsl"

layout(set = 1, binding = 0) uniform sampler2D sceneDepth;
layout(set = 1, binding = 4) uniform sampler2D fogLayer;

layout(push_constant) uniform Apply {
    vec4 params; // xy: 1 / target size
} apply;

// Metres ahead of the camera to the surface with depth `d` (the sky far).
float aheadAt(float d) {
    return d < 1.0 ? ubo.projection[3][2] / (d + ubo.projection[2][2]) : 1.0e6;
}

void main() {
    vec2 uv = gl_FragCoord.xy * apply.params.xy;
    float here = aheadAt(textureLod(sceneDepth, uv, 0.0).r);
    ivec2 size = textureSize(fogLayer, 0);
    vec2 f = uv * vec2(size) - 0.5;
    ivec2 i0 = ivec2(floor(f));
    vec2 t = f - vec2(i0);

    vec4 sum = vec4(0.0);
    float total = 0.0;
    vec4 nearest = vec4(0.0, 0.0, 0.0, 1.0);
    float nearestDistance = 1.0;
    float nearestGap = 1.0e30;
    for (int k = 0; k < 4; ++k) {
        ivec2 o = ivec2(k & 1, k >> 1);
        ivec2 texel = clamp(i0 + o, ivec2(0), size - 1);
        // The depth the fog pass marched this texel to: the same nearest
        // sample at the texel's centre (volumetric.frag).
        vec2 centre = (vec2(texel) + 0.5) / vec2(size);
        float there = aheadAt(textureLod(sceneDepth, centre, 0.0).r);
        vec4 fog = texelFetch(fogLayer, texel, 0);
        float bilinear = (o.x == 1 ? t.x : 1.0 - t.x) * (o.y == 1 ? t.y : 1.0 - t.y);
        // Within a few percent of this pixel's distance counts as the same
        // surface.
        float gap = abs(there - here) / max(min(here, there), 1.0e-3);
        float w = bilinear * exp(-gap * gap * 400.0) + 1.0e-6 * bilinear;
        sum += fog * w;
        total += w;
        if (gap < nearestGap) {
            nearestGap = gap;
            nearest = fog;
            nearestDistance = there;
        }
    }
    if (nearestGap < 0.15) {
        outColor = sum / max(total, 1.0e-12);
        return;
    }
    // No fog texel reached this surface: the nearest one's path, shortened
    // (or lengthened) to this pixel's. Along one view direction the fog's
    // optical depth grows about in proportion to distance (the march stops
    // at the volumetric distance); what it scatters toward the eye grows
    // with what it takes away.
    // The march's reach is measured along the ray, not straight ahead.
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float reach = max(ubo.cloudExtra.w, 1.0) /
                  length(vec3(ndc.x / ubo.projection[0][0], ndc.y / ubo.projection[1][1], 1.0));
    float ratio = clamp(min(here, reach) / max(min(nearestDistance, reach), 1.0e-3), 0.0, 64.0);
    float transmittance = pow(clamp(nearest.a, 1.0e-4, 1.0), ratio);
    vec3 scattered = nearest.a < 0.9999 ? nearest.rgb * (1.0 - transmittance) / (1.0 - nearest.a)
                                        : nearest.rgb * min(ratio, 1.0);
    outColor = vec4(scattered, transmittance);
}
