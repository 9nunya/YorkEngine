#version 450

// 3x3 tent upsample, mixed into the next larger level (alpha is the share), so
// the levels together hold as much light as the scene and not several times it.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D source;

layout(push_constant) uniform Up {
    // xy: filter radius in uv, z: this level's share.
    vec4 params;
} up;

void main() {
    vec2 r = up.params.xy;
    vec3 result = texture(source, vUv).rgb * 4.0;
    result += (texture(source, vUv + vec2(-r.x, 0.0)).rgb + texture(source, vUv + vec2(r.x, 0.0)).rgb +
               texture(source, vUv + vec2(0.0, -r.y)).rgb + texture(source, vUv + vec2(0.0, r.y)).rgb) * 2.0;
    result += texture(source, vUv + vec2(-r.x, -r.y)).rgb + texture(source, vUv + vec2(r.x, -r.y)).rgb +
              texture(source, vUv + vec2(-r.x, r.y)).rgb + texture(source, vUv + vec2(r.x, r.y)).rgb;
    outColor = vec4(result / 16.0, up.params.z);
}
