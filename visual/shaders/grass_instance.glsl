// Grass clumps rebuilt from their compact instance (render::GrassClump, 32
// bytes on binding 1). Needs frame_uniforms.glsl and wind.glsl first.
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

// Surviving clumps never widen past this: far out the grass stays grass.
const float kGrassMaxWiden = 5.0;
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

GrassVertex grassVertex(vec3 local, vec3 localNormal, vec4 lod, vec4 windParams) {
    GrassVertex v;
    vec3 root = inRootYaw.xyz;
    float keep = grassKeep(root, lod);
    v.culled = inSpreadHeightRank.z >= keep;
    float spread = inSpreadHeightRank.x * min(inversesqrt(keep), kGrassMaxWiden);
    float height = inSpreadHeightRank.y;

    // What is pressing this clump: the strongest press leans it away and
    // squashes it; any bloody one stains it.
    float pressure = 0.0;
    float blood = 0.0;
    vec2 away = vec2(1.0, 0.0);
    for (uint i = 0u; i < ubo.counts.w; ++i) {
        vec4 touch = ubo.grassTouch[i];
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
    v.world = root + flat_ + local.y * up;
    // A stained clump is trodden: it moves less in the wind.
    vec4 wind = windParams;
    if (blood > kGrassBloodShow)
        wind.xz *= 0.5;
    v.world += windOffset(v.world, root, wind);

    vec3 n = vec3(localNormal.x / spread, localNormal.y / max(height, 1.0e-4), localNormal.z / spread);
    v.normal = normalize(vec3(c * n.x + s * n.z, n.y, -s * n.x + c * n.z));
    v.blood = blood;
    return v;
}

// Pushes a culled clump's vertices outside the clip volume, so its
// triangles are dropped before rasterisation.
const vec4 kGrassCulledPosition = vec4(2.0, 2.0, 2.0, 1.0);
