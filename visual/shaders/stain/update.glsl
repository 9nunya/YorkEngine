// The stain atlas update (StainAtlases), a few times a second per atlas:
// reads the current atlas, writes the other of its ping-pong pair.
//   - drying: wetness (r) fades at the texel's own rate (a, a share of
//     0.1 per second; 0 never dries), slower on absorbent surfaces. The
//     texel's residue (g) and clot (b) only travel with it: what a stain
//     looks like as it dries is read from them when it is drawn (stain.glsl);
//   - wicking: inside the charts, wetness and the (premultiplied) stain
//     diffuse to the neighbouring texels, scaled by absorbency and wetness,
//     so a wet sleeve spreads and a dry one keeps its edges;
//   - seams: gutter texels (outside every chart) copy their strongest
//     in-chart neighbour, so bilinear sampling at a chart edge does not
//     fade the stain toward the empty gutter.
// STAIN_WET_FORMAT is the wetness image's storage format.
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0) uniform sampler2D srcColor;
layout(set = 0, binding = 1) uniform sampler2D srcWet;
layout(set = 0, binding = 2) uniform sampler2D chartMask;
layout(set = 0, binding = 3, rgba8) uniform writeonly image2D dstColor;
layout(set = 0, binding = 4, STAIN_WET_FORMAT) uniform writeonly image2D dstWet;

layout(push_constant) uniform Update {
    float dt;         // seconds since the last update
    float absorbency; // 0..1
    float dryRate;    // scale on each texel's own rate: 1 on bare skin, less on cloth
    int size;         // texels across
} u;

// Share of the difference to the neighbourhood moved per second, fully wet
// and fully absorbent.
const float kWick = 6.0;
// Wetness per second a texel's rate of 1 stands for (StainAtlases).
const float kRateScale = 0.1;

bool inChart(ivec2 p) {
    return texelFetch(chartMask, p, 0).r > 0.5;
}

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= u.size || p.y >= u.size)
        return;
    vec4 color = texelFetch(srcColor, p, 0);
    vec4 own = texelFetch(srcWet, p, 0);
    float wet = own.r;
    // Nearly all of a body is dry and stays so: nothing here or around it to
    // spread, and nothing left to dry. Four gathers see all nine texels.
    if (wet <= 0.0 && inChart(p)) {
        vec2 texel = 1.0 / vec2(textureSize(srcWet, 0));
        vec2 at = vec2(p) * texel;
        vec4 around = max(max(textureGather(srcWet, at, 0), textureGather(srcWet, at + vec2(texel.x, 0.0), 0)),
                          max(textureGather(srcWet, at + vec2(0.0, texel.y), 0), textureGather(srcWet, at + texel, 0)));
        if (max(max(around.x, around.y), max(around.z, around.w)) <= 0.0) {
            imageStore(dstColor, p, color);
            imageStore(dstWet, p, own);
            return;
        }
    }
    vec4 sumColor = vec4(0.0);
    float sumWet = 0.0;
    float count = 0.0;
    vec4 bestColor = vec4(0.0);
    float bestWet = 0.0;
    vec3 bestDry = vec3(0.0); // residue, clot, rate of the neighbour with the most stain
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0)
                continue;
            ivec2 q = p + ivec2(dx, dy);
            if (q.x < 0 || q.y < 0 || q.x >= u.size || q.y >= u.size || !inChart(q))
                continue;
            vec4 c = texelFetch(srcColor, q, 0);
            float w = texelFetch(srcWet, q, 0).r;
            sumColor += c;
            sumWet += w;
            count += 1.0;
            if (c.a > bestColor.a) {
                bestColor = c;
                bestDry = texelFetch(srcWet, q, 0).gba;
            }
            bestWet = max(bestWet, w);
        }
    }

    if (inChart(p)) {
        if (count > 0.0) {
            vec4 meanColor = sumColor / count;
            float meanWet = sumWet / count;
            float mobility = u.absorbency * max(wet, meanWet);
            float wick = clamp(kWick * u.dt * mobility, 0.0, 0.5);
            color = mix(color, meanColor, wick);
            wet = mix(wet, meanWet, clamp(kWick * u.dt * u.absorbency, 0.0, 0.5));
            // Stain that wicked into bare texels dries as what it came from.
            if (own.a <= 0.0 && own.g <= 0.0 && bestColor.a > 0.0)
                own.gba = bestDry;
        }
        wet = max(wet - own.a * kRateScale * u.dryRate * u.dt, 0.0);
    } else {
        // Gutter: the strongest in-chart neighbour, already dried with it
        // next update; nothing where no chart is near.
        color = bestColor;
        own.gba = bestDry;
        wet = max(bestWet - bestDry.z * kRateScale * u.dryRate * u.dt, 0.0);
    }
    imageStore(dstColor, p, clamp(color, 0.0, 1.0));
    imageStore(dstWet, p, vec4(wet, own.gba));
}
