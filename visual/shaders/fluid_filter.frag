#version 450

// The narrow-range filter (Truong & Yuksel, "A Narrow-Range Filter for
// Screen-Space Fluid Rendering", I3D 2018) over the liquid's forward
// distance (m, 0 = no liquid). A Gaussian whose world-sized kernel shrinks
// with distance, but each neighbour j of pixel i is used only within a
// narrow depth range:
//   behind by more than the range (or empty): taken as i's own distance
//     pushed back by the edge pull (mu): an edge curves away instead of
//     flattening, and a drop does not melt into what lies behind it
//   in front by more than the range: ignored, together with the neighbour
//     opposite it (bias correction: the kernel stays symmetric, so a
//     surface behind a drop is not bent by it)
// and the range grows along the surface it is following (dynamic range),
// nearest neighbours first, so a sheet seen at a grazing angle is not taken
// for an edge. Pass c.motion.z = 0 is one 1D pass along c.narrow.xy (the
// separable approximation, alternated across and down), 1 the paper's final
// 5x5 2D clean-up that hides the 1D passes' streaks.
// The kernel (and the edge pull) never reach further than the narrowest
// half-width across the screen of the drop in front (the source's green,
// carried through): a filament or a sheet seen edge on is smoothed along
// itself, not rounded into a tube as wide as the liquid's usual kernel.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec2 outSurface;

layout(set = 0, binding = 0) uniform sampler2D source;

#include "fluid_constants.glsl"

// The widest a 1D pass reaches, in pixels (FluidRenderer::kFilterReach).
const int kMaxReach = 24;
const float kEmpty = 1.0e30;
// The narrowest kernel, in pixels.
const float kMinSigma = 2.0;

float fetchDistance(ivec2 pixel) {
    ivec2 size = textureSize(source, 0);
    if (any(lessThan(pixel, ivec2(0))) || any(greaterThanEqual(pixel, size)))
        return kEmpty;
    float d = texelFetch(source, pixel, 0).r;
    return d > 0.0 ? d : kEmpty;
}

// Adds a symmetric pair of neighbours at Gaussian weight `g`.
void accumulate(float zi, float za, float zb, float g, float range, float pull, inout float behindRange,
                inout float frontRange, inout float sum, inout float weight) {
    // A neighbour far in front belongs to something else: drop the pair.
    if (za < zi - frontRange || zb < zi - frontRange)
        return;
    float values[2] = float[](za, zb);
    for (int k = 0; k < 2; ++k) {
        float z = values[k];
        if (z > zi + behindRange) {
            sum += g * (zi + pull);
        } else {
            sum += g * z;
            behindRange = max(behindRange, z - zi + range);
            frontRange = max(frontRange, zi - z + range);
        }
        weight += g;
    }
}

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec2 centre = texelFetch(source, pixel, 0).rg;
    float zi = centre.r;
    if (zi <= 0.0) {
        outSurface = vec2(0.0);
        return;
    }
    // The front drop's narrowest half-width (m); 0 from an older target.
    float width = centre.g > 0.0 ? centre.g : c.motion.w;
    float range = c.narrow.z;
    float pull = min(c.narrow.w, width);
    float behindRange = range;
    float frontRange = range;
    float sum = zi;
    float weight = 1.0;
    // sigma_i = H * sigma / (2 |z_i| tan(fov / 2)): pixels per metre at z_i.
    // Far away, where the drops are a pixel or less, the kernel keeps a
    // couple of pixels: the drops' bumps are then pixel noise, and the
    // narrow range still keeps separate bodies apart.
    float widthPixels = width * c.screen.z / zi;
    float sigma = max(min(c.motion.w, width) * c.screen.z / zi, min(kMinSigma, max(widthPixels, 0.5)));
    if (int(c.motion.z + 0.5) == 1) {
        // 2D clean-up over 5x5: twelve opposing pairs, nearest first.
        const ivec2 kHalf[12] = ivec2[](ivec2(1, 0), ivec2(0, 1), ivec2(1, 1), ivec2(1, -1), ivec2(2, 0),
                                        ivec2(0, 2), ivec2(2, 1), ivec2(1, 2), ivec2(2, -1), ivec2(1, -2),
                                        ivec2(2, 2), ivec2(2, -2));
        float s = clamp(sigma, 0.5, 2.0);
        for (int n = 0; n < 12; ++n) {
            ivec2 o = kHalf[n];
            float g = exp(-float(dot(o, o)) / (2.0 * s * s));
            accumulate(zi, fetchDistance(pixel + o), fetchDistance(pixel - o), g, range, pull, behindRange,
                       frontRange, sum, weight);
        }
    } else {
        // The kernel spans 3 sigma.
        int reach = min(int(ceil(3.0 * sigma)), kMaxReach);
        ivec2 step = ivec2(c.narrow.xy);
        float inv = 1.0 / (2.0 * sigma * sigma);
        for (int r = 1; r <= reach; ++r) {
            float g = exp(-float(r * r) * inv);
            accumulate(zi, fetchDistance(pixel + step * r), fetchDistance(pixel - step * r), g, range, pull,
                       behindRange, frontRange, sum, weight);
        }
    }
    outSurface = vec2(sum / weight, centre.g);
}
