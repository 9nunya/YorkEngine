// Lamp light that has bounced off the walls, from a grid of baked probes
// (LightProbes). Include after frame_uniforms.glsl.

layout(set = 0, binding = 5) uniform sampler3D lightProbes;

// Irradiance arriving at a surface facing `normal`, and in `mirrored` what
// arrives from around `mirror`, both from one place in the grid. The texture holds three
// grids one behind the other in z: red's, green's and blue's four numbers
// (even light, and its lean along x, y and z).
vec3 bouncedLight(vec3 worldPosition, vec3 normal, vec3 mirror, out vec3 mirrored) {
    mirrored = vec3(0.0);
    if (ubo.probeOrigin.w <= 0.0)
        return vec3(0.0);
    vec3 dims = ubo.probeSize.xyz;
    // Step off the surface, so the probes behind a wall do not count.
    vec3 cell = (worldPosition - ubo.probeOrigin.xyz) * ubo.probeSize.w + normal * 0.35;
    // Outside the baked box its edge carries on for a few metres.
    vec3 beyond = max(max(-cell, cell - (dims - 1.0)), vec3(0.0));
    float fade = clamp(1.0 - max(beyond.x, max(beyond.y, beyond.z)) / 4.0, 0.0, 1.0);
    if (fade <= 0.0)
        return vec3(0.0);
    vec3 at = (clamp(cell, vec3(0.0), dims - 1.0) + 0.5) / vec3(dims.xy, dims.z * 3.0);
    mat3x4 light = mat3x4(textureLod(lightProbes, at, 0.0),
                          textureLod(lightProbes, at + vec3(0.0, 0.0, 1.0 / 3.0), 0.0),
                          textureLod(lightProbes, at + vec3(0.0, 0.0, 2.0 / 3.0), 0.0));
    float strength = ubo.probeOrigin.w * fade;
    mirrored = max(vec4(1.0, mirror) * light, vec3(0.0)) * strength;
    return max(vec4(1.0, normal) * light, vec3(0.0)) * strength;
}
