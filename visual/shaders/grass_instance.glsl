// Grass clumps rebuilt from their compact instance (render::GrassClump, 32
// bytes on binding 1). Needs frame_uniforms.glsl first.
//
// Distance LOD: a tile's clumps are sorted by rank, and a clump is kept
// while its rank is under the fraction its distance can afford,
//     keep = clamp(lod.z * lod.x / d^2, lod.y, 1)
// i.e. every clump within sqrt(lod.x) metres, then a density falling with
// the square of the distance -- the clumps per pixel stay about constant,
// which is what bounds the cost. Survivors widen by 1/sqrt(keep) so the
// thinner grass still covers the ground. Rank is per clump and the test is
// per clump, so the thinning is a smooth dither, never a tile popping.
//
// Trampling and blood come from the frame uniforms (counts.w touches),
// matching GrassInstance::responseAt, so a tile never re-uploads for them.

layout(location = 5) in vec4 inRootYaw;          // root (m), yaw (rad)
layout(location = 6) in vec3 inSpreadHeightRank; // horizontal scale, height, rank
layout(location = 7) in uint inTint;             // index into ubo.grassTint
// Per blade (Landscape writes it into every clump mesh): x this blade's own
// random 0..1, y how far along the blade from root (0) to tip (1).
layout(location = 4) in vec2 inBlade;

// Surviving clumps never widen past this: far out the grass stays grass.
const float kGrassMaxWiden = 7.0;
const float kGrassBloodShow = 0.08;

struct GrassVertex {
    vec3 world;
    vec3 normal;
    float blood;
    bool culled;
};

float grassKeep(vec3 root, vec4 lod) {
    vec3 toRoot = root - ubo.cameraPosition.xyz;
    return clamp(lod.z * lod.x / max(dot(toRoot, toRoot), 1.0e-4), lod.y, 1.0);
}

float grassHash(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

// Wind on one blade. A broad gust envelope rolls across the field, but it
// only sets how hard the wind is blowing there: each clump sways to its own
// rhythm, and each blade inside it has its own stiffness, frequency, phase
// and side-to-side wobble, so neighbouring blades never move as one sheet.
// `t` runs root (0) to tip (1) along the blade, so a blade lying over bends
// from its root like a standing one.
vec3 grassWindOffset(vec3 root, vec4 params, vec2 blade) {
    vec2 wind = ubo.wind.xz;
    float speed2 = dot(wind, wind);
    if (speed2 < 1.0e-6 || (params.x <= 0.0 && params.z <= 0.0))
        return vec3(0.0);
    float speed = sqrt(speed2);
    vec2 along = wind / speed;
    vec2 across = vec2(-along.y, along.x);
    float time = ubo.moonParams.w;
    float t = clamp(blade.y, 0.0, 1.0);

    // The gust envelope: long, slow and broken up across the wind, so it
    // reads as patches of stronger wind rather than a front.
    float travel = dot(root.xz, along) - time * max(speed, 1.0) * 1.2;
    float crossing = sin(dot(root.xz, across) * 0.17 + time * 0.23);
    float envelope = 0.5 + 0.5 * sin(travel * 0.29 + 1.9 * crossing);
    float gust = mix(0.7, 0.4 + 0.7 * envelope, ubo.wind.w);

    // The clump: its own period and phase.
    float clumpRand = grassHash(root.xz * 1.37);
    float clumpPhase = clumpRand * 6.2831853;
    float clumpRate = mix(1.4, 2.6, fract(clumpRand * 7.13));
    float clumpSway = sin(time * clumpRate + clumpPhase);

    // The blade: stiffness, rate and phase all its own.
    float id = fract(blade.x + clumpRand * 0.6180340);
    float stiffness = mix(0.55, 1.5, fract(id * 3.71));
    float bladeRate = mix(4.5, 9.0, fract(id * 11.3)) * (0.75 + 0.25 * min(speed, 4.0));
    float bladePhase = id * 6.2831853;
    float bladeSway = sin(time * bladeRate + bladePhase);
    float wobble = sin(time * bladeRate * 0.71 + bladePhase * 1.9 + clumpPhase);

    float bend = params.x * t * t * stiffness;
    float push = gust * (1.0 + 0.3 * clumpSway) + 0.28 * bladeSway * (0.4 + 0.6 * envelope);
    float side = 0.35 * wobble + 0.15 * clumpSway * (fract(clumpRand * 3.3) - 0.5);
    vec2 offset = (along * push + across * side) * speed * bend;
    // Tip flutter, out of step blade to blade.
    offset += across * params.z * t * sin(time * mix(7.0, 11.0, fract(id * 5.9)) + bladePhase * 3.0);
    // A bent blade is shorter, not longer.
    float drop = dot(offset, offset) / max(params.y * 2.0, 0.01);
    return vec3(offset.x, -min(drop, params.y * 0.6), offset.y);
}

GrassVertex grassVertex(vec3 local, vec3 localNormal, vec4 lod, vec4 windParams) {
    GrassVertex v = GrassVertex(vec3(0.0), vec3(0.0), 0.0, false);
    vec3 root = inRootYaw.xyz;
    float keep = grassKeep(root, lod);
    v.culled = inSpreadHeightRank.z >= keep;
    if (v.culled) return v;
    float spread = inSpreadHeightRank.x * min(inversesqrt(keep), kGrassMaxWiden);
    float height = inSpreadHeightRank.y;

    // What is pressing this clump: the strongest press leans it away and
    // squashes it; any bloody one stains it.
    float pressure = 0.0;
    float blood = 0.0;
    vec2 away = vec2(1.0, 0.0);
    // Low bit of lod.w selects the source material colour. The remaining bits name the
    // touches whose footprints can reach this tile, in original order.
    uint touches = uint(lod.w) >> 1u;
    float flatten = 0.0;
    while (touches != 0u) {
        int i = findLSB(touches);
        touches &= touches - 1u;
        vec4 touch = ubo.grassTouch[i];
        vec4 info = ubo.grassTouchInfo[i];
        if (info.w > 0.0) {
            // Evaluate contact at the clump root. Every vertex follows
            // the same height scale, even at the collider's edge.
            vec2 axis = info.xz;
            vec2 delta = root.xz - touch.xz;
            float along = clamp(dot(delta, axis) / max(dot(axis, axis), 1.0e-6), -1.0, 1.0);
            vec2 separation = delta - axis * along;
            float reach = info.w + min(spread * 0.3, 0.16);
            float footprint = 1.0 - smoothstep(info.w * info.w, reach * reach, dot(separation, separation));
            float underside = touch.y + info.y * along - info.w;
            float grounding = 1.0 - smoothstep(0.03, max(height, 0.08), underside - root.y);
            flatten = max(flatten, footprint * grounding);
            continue;
        }
        vec2 delta = root.xz - touch.xz;
        float distance = length(delta);
        if (distance >= touch.w || abs(root.y - touch.y) > 1.0)
            continue;
        float influence = ubo.grassTouchInfo[i].x * (1.0 - distance / touch.w);
        if (influence > pressure) {
            pressure = influence;
            away = distance > 1.0e-4 ? delta / distance : vec2(1.0, 0.0);
        }
        if (ubo.grassTouchInfo[i].y > 0.5)
            blood = max(blood, influence);
    }

    // Blood that has landed on the clump and stayed (baked into its tint's
    // upper bits by the stained tile); a passing touch only adds to it.
    blood = max(blood, float((inTint >> 8u) & 0xFFu) / 255.0);

    // The clump's frame: yaw about +Y (as glm::rotate), scaled, with the up
    // axis leaned and shortened by the press, root fixed.
    float c = cos(inRootYaw.w);
    float s = sin(inRootYaw.w);
    vec2 across = local.xz * spread;
    vec3 flat_ = vec3(c * across.x + s * across.y, 0.0, -s * across.x + c * across.y);
    vec3 up = vec3(away.x * height * pressure, height * (1.0 - 0.7 * pressure), away.y * height * pressure);
    up *= 1.0 - 0.92 * flatten;
    v.world = root + flat_ + local.y * up;
    // A stained clump is trodden: it moves less in the wind.
    vec4 wind = windParams;
    wind.xz *= 1.0 - flatten;
    if (blood > kGrassBloodShow)
        wind.xz *= 0.5;
    v.world += grassWindOffset(root, wind, inBlade);

    vec3 n = vec3(localNormal.x / spread, localNormal.y / max(height, 1.0e-4), localNormal.z / spread);
    v.normal = normalize(vec3(c * n.x + s * n.z, n.y, -s * n.x + c * n.z));
    v.blood = blood;
    return v;
}

// Pushes a culled clump's vertices outside the clip volume, so its
// triangles are dropped before rasterisation.
const vec4 kGrassCulledPosition = vec4(2.0, 2.0, 2.0, 1.0);
