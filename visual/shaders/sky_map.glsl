// Equirectangular sky map addressing, with resolution packed toward the
// horizon (latitude mapped through a square root). v = 0 is straight up.
const float kSkyMapPi = 3.14159265359;

// Every lit pixel comes through here twice, and exact arc functions cost it
// more than the lookups themselves: these polynomials are within 1.3e-4 radians,
// far less than one texel of the map.
float skyMapAsin(float y) {
    // For y in 0..1; exact at both ends, so the horizon stays put.
    return 0.5 * kSkyMapPi - sqrt(1.0 - y) * (0.5 * kSkyMapPi + y * (-0.2121144 + y * (0.0742610 - 0.0187293 * y)));
}

float skyMapAtan(float y, float x) {
    vec2 a = abs(vec2(x, y));
    float r = min(a.x, a.y) / max(max(a.x, a.y), 1.0e-9);
    float r2 = r * r;
    float angle = r * (0.99997726 + r2 * (-0.33262347 + r2 * (0.19354346 + r2 * (-0.11643287 +
                  r2 * (0.05265332 - 0.01172120 * r2)))));
    angle = a.y > a.x ? 0.5 * kSkyMapPi - angle : angle;
    angle = x < 0.0 ? kSkyMapPi - angle : angle;
    return y < 0.0 ? -angle : angle;
}

vec2 skyMapUv(vec3 dir) {
    float latitude = skyMapAsin(min(abs(dir.y), 1.0));
    float v = 0.5 - 0.5 * sign(dir.y) * sqrt(max(latitude, 0.0) / (0.5 * kSkyMapPi));
    // Straight up or down has no longitude: any will do there.
    return vec2(skyMapAtan(dir.z, dir.x) / (2.0 * kSkyMapPi) + 0.5, v);
}

vec3 skyMapDirection(vec2 uv) {
    float s = (0.5 - uv.y) * 2.0;
    float latitude = sign(s) * s * s * 0.5 * kSkyMapPi;
    float longitude = (uv.x - 0.5) * 2.0 * kSkyMapPi;
    return vec3(cos(latitude) * cos(longitude), sin(latitude), cos(latitude) * sin(longitude));
}
