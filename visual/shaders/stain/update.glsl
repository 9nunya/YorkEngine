// The stain atlas update (StainAtlases), a few times a second per atlas:
// reads the current atlas, writes the other of its ping-pong pair.
//   - drying: wetness fades, slower on absorbent surfaces;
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
    float dryRate;    // wetness lost per second
    int size;         // texels across
} u;

// Share of the difference to the neighbourhood moved per second, fully wet
// and fully absorbent.
const float kWick = 6.0;

bool inChart(ivec2 p) {
    return texelFetch(chartMask, p, 0).r > 0.5;
}

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= u.size || p.y >= u.size)
        return;
    vec4 color = texelFetch(srcColor, p, 0);
    float wet = texelFetch(srcWet, p, 0).r;
    vec4 sumColor = vec4(0.0);
    float sumWet = 0.0;
    float count = 0.0;
    vec4 bestColor = vec4(0.0);
    float bestWet = 0.0;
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
            if (c.a > bestColor.a)
                bestColor = c;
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
        }
        wet = max(wet - u.dryRate * u.dt, 0.0);
    } else {
        // Gutter: the strongest in-chart neighbour, already dried with it
        // next update; nothing where no chart is near.
        color = bestColor;
        wet = max(bestWet - u.dryRate * u.dt, 0.0);
    }
    imageStore(dstColor, p, clamp(color, 0.0, 1.0));
    imageStore(dstWet, p, vec4(wet));
}
