// How a liquid surface is lit (fluid_composite.frag, fluid_sprite.frag),
// with the scene's own lighting (lighting.glsl): every frame light with the
// sun's cascaded shadow, the sky map's diffuse light and reflection. As
// light does in a liquid:
//   refraction    what is behind, seen along the ray Snell's law bends at
//                 the surface (index c.surface.x), as far sideways as that
//                 ray drifts over the liquid's real depth there (never more
//                 than the gap to the opaque scene behind it). A thin film's
//                 parallel back face bends the light back, so only that
//                 drift shows: a millimetre film barely moves what is
//                 behind; a thick body (a drop, a stream) bends it again on
//                 the way out, like a lens. Sampled sharp from a copy of the
//                 scene (blurred only by a rough surface), never from
//                 anything in front of the liquid.
//   absorption    Beer-Lambert: exp(-absorption * depth) per channel,
//                 so blood is red where thin and nearly black where deep
//   scattering    a turbid liquid (blood) turns into its own lit colour as it
//                 deepens: 1 - exp(-scattering * thickness) of it, lit with
//                 a wrapped diffuse (light carried under the surface)
//   opacity       an opaque liquid (mud, paint) is lit diffusely throughout
//   reflection    Fresnel (Schlick) of the sky along the reflected ray,
//                 blurred by roughness, and a GGX highlight per light
// `confidence` (0..1) is how far the normal can be trusted at this pixel's
// scale. Where it cannot (a drop a pixel or two across, a sliver at an edge),
// the Fresnel reflectance falls back to its average over a sphere seen whole,
// F0 + (1 - F0) / 21, instead of the grazing-angle value that reads as a
// white rim, and refraction and highlights fade with it (a highlight a
// pixel wide only flickers).
// Include after frame_uniforms.glsl, sky_map.glsl, the frame set's samplers,
// lighting.glsl and fluid_constants.glsl.

layout(set = 2, binding = 0) uniform sampler2D opaqueDistance; // m in front of the camera
layout(set = 2, binding = 1) uniform sampler2D thicknessMap;   // m of liquid looked through
layout(set = 2, binding = 2) uniform sampler2D sceneColor;     // the scene before this liquid (a copy)
layout(set = 2, binding = 3) uniform sampler2D surfaceDistance; // the filtered surface, m (0 = none)

// Whether the liquid at `pixel` is a drop on its own rather than part of a
// body: few of the 7x7 pixels round it hold surface (a drop two pixels in
// radius covers about 13, the edge of a pool 28). A small drop on its own is
// a sprite (fluid_sprite.frag); in a body it is part of the surface.
bool isolatedDrop(ivec2 pixel) {
    ivec2 last = textureSize(surfaceDistance, 0) - 1;
    int covered = 0;
    for (int y = -3; y <= 3; ++y)
        for (int x = -3; x <= 3; ++x)
            covered += texelFetch(surfaceDistance, clamp(pixel + ivec2(x, y), ivec2(0), last), 0).r > 0.0 ? 1 : 0;
    return covered < 22;
}

vec3 shadeLiquid(vec2 uv, vec3 P, vec3 N, vec3 V, float forward, float thickness, float confidence) {
    float roughness = clamp(c.albedo.w, 0.02, 1.0);
    float NoV = clamp(dot(N, V), 1.0e-3, 1.0);
    float opacity = clamp(c.absorption.w, 0.0, 1.0);

    // The liquid's real depth here: the chords added up, but never more
    // than the gap to what is behind it (overlapping drops count twice).
    vec2 here = clamp(uv, c.copied.xy, c.copied.zw);
    float gap = max(texture(opaqueDistance, here).r - forward, 0.0);
    float depth = min(min(thickness, gap), 0.25);
    // Sideways drift per metre along the view of the refracted ray (the
    // tangent of the angle Snell's law turns it by), over that depth.
    vec3 T = refract(-V, N, 1.0 / max(c.surface.x, 1.0));
    vec3 drift = dot(T, T) > 0.0 ? T / max(dot(T, -V), 0.2) + V : vec3(0.0);
    float lens = 1.0 + smoothstep(0.002, 0.03, depth);
    vec3 offset = mat3(ubo.view) * (drift * depth * lens * confidence);
    vec2 bend = vec2(offset.x, -offset.y) * c.screen.z / max(forward + 0.5 * depth, 1.0e-3) * c.screen.xy;
    vec2 refractedUv = clamp(uv + bend, c.copied.xy, c.copied.zw);
    // Never what is in front of the liquid: then straight through.
    if (texture(opaqueDistance, refractedUv).r < forward)
        refractedUv = here;
    vec3 behind = texture(sceneColor, refractedUv).rgb;
    // A rough surface scatters what comes through: a few pixels' blur, as
    // wide as the roughness and the depth allow (none on clear water).
    float blurPixels = 6.0 * roughness * roughness * smoothstep(0.0, 0.02, depth);
    if (blurPixels > 0.25) {
        vec2 r = blurPixels * c.screen.xy;
        behind = 0.2 * behind;
        behind += 0.2 * texture(sceneColor, clamp(refractedUv + vec2(r.x, 0.5 * r.y), c.copied.xy, c.copied.zw)).rgb;
        behind += 0.2 * texture(sceneColor, clamp(refractedUv + vec2(-0.5 * r.x, r.y), c.copied.xy, c.copied.zw)).rgb;
        behind += 0.2 * texture(sceneColor, clamp(refractedUv + vec2(-r.x, -0.5 * r.y), c.copied.xy, c.copied.zw)).rgb;
        behind += 0.2 * texture(sceneColor, clamp(refractedUv + vec2(0.5 * r.x, -r.y), c.copied.xy, c.copied.zw)).rgb;
    }
    vec3 transmitted = behind * exp(-c.absorption.rgb * depth);

    float F0 = c.surface.y;
    // The liquid's own drops are in the shadow map too (when it casts
    // shadows), and the filtered surface lies a little inside them: the sun
    // is looked up two drop radii out from it, so the liquid is shadowed by
    // others, not speckled by itself.
    vec3 shadowPoint = P + N * (2.0 * c.surface.w);
    vec3 diffuseLight = ubo.ambientColor.rgb;
    vec3 specular = vec3(0.0);
    for (uint index = 0u; index < ubo.counts.x; ++index) {
        LightData light = ubo.lights[index];
        vec3 L;
        float attenuation;
        if (!lightIncidence(light, P, L, attenuation))
            continue;
        float rawNoL = dot(N, L);
        // Light carried under the surface reaches a little past the terminator.
        float wrapped = clamp((rawNoL + 0.5) / 1.5, 0.0, 1.0);
        if (wrapped <= 0.0)
            continue;
        float visibility = isShadowLight(index) ? sampleShadow(shadowPoint, abs(rawNoL), N) : 1.0;
        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.a * attenuation * visibility;
        diffuseLight += radiance * wrapped / kPi;
        float NoL = max(rawNoL, 0.0);
        if (NoL > 0.0) {
            vec3 H = normalize(V + L);
            float D = distributionGgx(max(dot(N, H), 0.0), roughness);
            float G = geometrySchlickGgx(NoV, roughness) * geometrySchlickGgx(NoL, roughness);
            float F = fresnelSchlick(max(dot(H, V), 0.0), vec3(F0)).x;
            specular += radiance * (D * G * F / max(4.0 * NoV * NoL, 1.0e-5)) * NoL;
        }
    }

    vec3 R = reflect(-V, N);
    vec3 reflected = ubo.ambientColor.rgb;
    if (ubo.atmosphere.w > 0.0) {
        float maxMip = float(textureQueryLevels(skyMap) - 1);
        diffuseLight += textureLod(skyMap, skyMapUv(N), max(maxMip - 1.0, 0.0)).rgb * ubo.atmosphere.w;
        // A reflection that points into the surface is hidden by it.
        float horizon = clamp(1.0 + dot(R, N), 0.0, 1.0);
        reflected = textureLod(skyMap, skyMapUv(R), roughness * max(maxMip - 1.0, 0.0)).rgb * ubo.atmosphere.w *
                    horizon * horizon;
    }

    float turbid = 1.0 - exp(-c.surface.z * depth);
    vec3 body = mix(transmitted, c.albedo.rgb * diffuseLight, max(opacity, turbid));
    float averaged = F0 + (1.0 - F0) / 21.0;
    float fresnel = mix(averaged, F0 + (1.0 - F0) * pow(1.0 - NoV, 5.0), confidence);
    return body * (1.0 - fresnel) + reflected * fresnel + specular * confidence;
}
