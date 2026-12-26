// What light a particle takes: it has no surface, so the scene's lamps reach
// it from every side, a little more on the side they are on.
vec3 particleLight(vec3 P) {
    vec3 total = ubo.ambientColor.rgb;
    // Under a sky the light from all round is the sky's, a little of it from below.
    if (ubo.atmosphere.w > 0.0) {
        float mip = max(float(textureQueryLevels(skyMap) - 1) - 1.0, 0.0);
        total += (textureLod(skyMap, skyMapUv(vec3(0.0, 1.0, 0.0)), mip).rgb * 0.65 +
                  textureLod(skyMap, skyMapUv(normalize(vec3(0.3, -0.4, 0.2))), mip).rgb * 0.35) * ubo.atmosphere.w;
    }
    for (uint index = 0u; index < ubo.counts.x; ++index) {
        LightData light = ubo.lights[index];
        vec3 L;
        float attenuation;
        if (!lightIncidence(light, P, L, attenuation))
            continue;
        total += light.colorIntensity.rgb * light.colorIntensity.a * attenuation *
                 lightVisibility(index, light, P, 1.0, L) * 0.55 / kPi;
    }
    return total;
}
