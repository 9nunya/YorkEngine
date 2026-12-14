// Wind for instanced plants. Needs frame_uniforms.
//   params.x  metres the tip leans per m/s of wind (the whole plant bends)
//   params.y  the plant's height in metres
//   params.z  metres of flutter per m/s at the outer branches / blade tips
//   params.w  plant stiffness: its sway frequency in Hz (0 picks 0.35)
//
// Gusts are a field of rolling waves carried along the wind, so a meadow
// shows bands of bent grass travelling across it and neighbouring trees
// move together. Each plant also rocks at its own frequency, and its outer
// parts flutter faster than the whole.

float windHash(vec2 p) {
    return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453);
}

float windNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(windHash(i), windHash(i + vec2(1, 0)), f.x),
               mix(windHash(i + vec2(0, 1)), windHash(i + vec2(1, 1)), f.x), f.y);
}

// 0..~1.6: how hard the wind is blowing at a place now.
float windGust(vec2 xz, vec3 wind, float time, float gustiness) {
    float speed = length(wind.xz);
    vec2 along = speed > 1e-3 ? wind.xz / speed : vec2(1.0, 0.0);
    // Carried with the wind (a bit faster than it, as gust fronts are).
    vec2 p = xz - along * time * max(speed, 1.0) * 1.4;
    float broad = windNoise(p * 0.018);
    float waves = windNoise(vec2(dot(p, along) * 0.11, dot(p, vec2(-along.y, along.x)) * 0.035));
    float gust = broad * 0.55 + waves * 0.75;
    gust = smoothstep(0.25, 1.15, gust);
    return mix(0.75, 0.25 + 1.35 * gust, clamp(gustiness, 0.0, 1.0));
}

vec3 windOffset(vec3 world, vec3 origin, vec4 params) {
    float height = params.y;
    if ((params.x <= 0.0 && params.z <= 0.0) || height <= 0.0)
        return vec3(0.0);
    vec3 wind = vec3(ubo.wind.x, 0.0, ubo.wind.z);
    float speed = length(wind);
    if (speed < 1e-3)
        return vec3(0.0);
    vec3 along = wind / speed;
    vec3 across = vec3(-along.z, 0.0, along.x);
    float time = ubo.moonParams.w;
#ifdef INSTANCE_WIND
    float gust = inWind.x;
    float phase = inWind.y;
    float rock = inWind.z;
#else
    float gustiness = ubo.wind.w;
    float phase = windHash(origin.xz) * 6.2831853;
    float gust = windGust(origin.xz, wind, time, gustiness);

    float frequency = params.w > 0.0 ? params.w : 0.35;
    float rock = sin(time * 6.2831853 * frequency + phase) * 0.35 + sin(time * 6.2831853 * frequency * 2.3 + phase * 1.7) * 0.12;
#endif

    // The whole plant: a lean that follows the gusts, plus rocking about it
    // at its own frequency, bending more toward the top.
    float t = clamp((world.y - origin.y) / height, 0.0, 1.2);
    float bend = t * t;
    float sway = params.x * speed * bend * (gust + rock * (0.4 + gust * 0.6));
    vec3 offset = along * sway + across * (params.x * speed * bend * rock * 0.35);
    // Bent things get shorter: keep the length roughly.
    offset.y -= sway * sway / max(height * 2.0, 0.01);

    // Outer branches and blade tips: quick flutter that grows with the
    // distance from the stem and with the gusts.
    if (params.z > 0.0) {
        vec2 fromStem = world.xz - origin.xz;
        float reach = length(fromStem);
        float outer = clamp(reach / max(height * 0.25, 0.05), 0.0, 1.0);
        float tip = max(outer, t);
        float flutterPhase = dot(world, vec3(1.7, 2.3, 1.3)) + phase;
        float flutter = sin(time * 7.3 + flutterPhase) * 0.6 + sin(time * 13.1 + flutterPhase * 1.9) * 0.4;
        float amount = params.z * speed * tip * (0.35 + gust);
        offset += vec3(0.0, 1.0, 0.0) * flutter * amount * 0.6 + along * (flutter * 0.5 + 0.5) * amount;
    }
    return offset;
}
