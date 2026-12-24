#version 450

// A fixed amount of work shaped like a lit pixel (arithmetic, and reads of a
// half float image as large as the screen), timed by render::rateGpu.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D previousPass;

void main() {
    vec4 sum = vec4(0.0);
    vec3 n = normalize(vec3(vUv * 2.0 - 1.0, 1.0));
    for (int i = 0; i < 12; ++i) {
        float a = float(i) * 2.3999632;
        vec4 tap = textureLod(previousPass, vUv + vec2(cos(a), sin(a)) * (0.002 + 0.004 * float(i)), 0.0);
        vec3 l = normalize(vec3(cos(a + tap.r), sin(a + tap.g), 1.0 + tap.b));
        vec3 h = normalize(l + vec3(0.0, 0.0, 1.0));
        float lobe = max(dot(n, h), 0.0);
        float d = lobe * lobe * (0.04 - 1.0) + 1.0;
        sum += vec4(l * max(dot(n, l), 0.0) + 0.04 / (3.14159 * d * d), 1.0) * 0.08 + tap * 0.01;
    }
    outColor = fract(sum);
}
