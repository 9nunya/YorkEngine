#version 450

// The scene, downsampled several times (a cheap wide blur), sampled linearly.
layout(set = 0, binding = 0) uniform sampler2D blurred;

layout(push_constant) uniform Vignette {
    vec4 colorIntensity; // rgb (sRGB), intensity
    vec4 shape;          // radius, softness, blur, aspect (width / height)
    vec4 flags;          // x: 1 when the target stores sRGB (colour is linearised)
} vignette;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

vec3 toLinear(vec3 color) {
    return mix(color / 12.92, pow((color + 0.055) / 1.055, vec3(2.4)), step(0.04045, color));
}

void main() {
    // Distance from the centre, 0 there and 1 in the corners, round on screen.
    vec2 offset = (vUv - 0.5) * vec2(vignette.shape.w, 1.0);
    float corner = length(vec2(vignette.shape.w, 1.0) * 0.5);
    float distanceFromCentre = length(offset) / corner;
    float edge = smoothstep(vignette.shape.x, vignette.shape.x + max(vignette.shape.y, 1e-3), distanceFromCentre);

    float tint = clamp(vignette.colorIntensity.a, 0.0, 1.0) * edge;
    float blur = clamp(vignette.shape.z, 0.0, 1.0) * edge;

    // A small tent over the low-resolution copy smooths its texels out.
    vec2 texel = 1.0 / vec2(textureSize(blurred, 0));
    vec3 soft = texture(blurred, vUv).rgb * 4.0;
    soft += texture(blurred, vUv + vec2(texel.x, 0.0)).rgb * 2.0;
    soft += texture(blurred, vUv - vec2(texel.x, 0.0)).rgb * 2.0;
    soft += texture(blurred, vUv + vec2(0.0, texel.y)).rgb * 2.0;
    soft += texture(blurred, vUv - vec2(0.0, texel.y)).rgb * 2.0;
    soft += texture(blurred, vUv + texel).rgb;
    soft += texture(blurred, vUv - texel).rgb;
    soft += texture(blurred, vUv + vec2(texel.x, -texel.y)).rgb;
    soft += texture(blurred, vUv + vec2(-texel.x, texel.y)).rgb;
    soft /= 16.0;

    vec3 color = vignette.flags.x > 0.5 ? toLinear(vignette.colorIntensity.rgb) : vignette.colorIntensity.rgb;

    // Blended over the scene: scene * (1 - a) + c * a should equal the scene
    // blurred by `blur`, then tinted by `tint`. With a = 1 - (1 - b)(1 - t)
    // that is c * a = soft * b * (1 - t) + color * t.
    float alpha = 1.0 - (1.0 - blur) * (1.0 - tint);
    vec3 premultiplied = soft * blur * (1.0 - tint) + color * tint;
    outColor = vec4(alpha > 1e-5 ? premultiplied / alpha : vec3(0.0), alpha);
}
