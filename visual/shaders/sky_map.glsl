// Equirectangular sky map addressing, with resolution packed toward the
// horizon (latitude mapped through a square root). v = 0 is straight up.
const float kSkyMapPi = 3.14159265359;

vec2 skyMapUv(vec3 dir) {
    float latitude = asin(clamp(dir.y, -1.0, 1.0));
    float v = 0.5 - 0.5 * sign(latitude) * sqrt(abs(latitude) / (0.5 * kSkyMapPi));
    // atan(0, 0) is undefined: straight up or down (a flat floor's normal)
    // would turn into NaN, so the poles take any longitude.
    float u = abs(dir.x) + abs(dir.z) < 1.0e-6 ? 0.5 : atan(dir.z, dir.x) / (2.0 * kSkyMapPi) + 0.5;
    return vec2(u, v);
}

vec3 skyMapDirection(vec2 uv) {
    float s = (0.5 - uv.y) * 2.0;
    float latitude = sign(s) * s * s * 0.5 * kSkyMapPi;
    float longitude = (uv.x - 0.5) * 2.0 * kSkyMapPi;
    return vec3(cos(latitude) * cos(longitude), sin(latitude), cos(latitude) * sin(longitude));
}
