#version 450

// One direction of a separable bilateral filter over the liquid's depth
// (forward distance, 0 = no liquid): the drops' bumps melt into one surface
// while a drop well in front of another stays a separate edge. The radius is
// a fixed world size, so the filter is as wide on screen as a drop is.
layout(location = 0) in vec2 vUv;
layout(location = 0) out float outDistance;

layout(set = 0, binding = 0) uniform sampler2D distanceMap;

layout(push_constant) uniform Smooth {
    vec4 step;   // xy one texel along the filter's direction (uv)
    vec4 params; // x world radius (m), y pixels per metre at 1 m (P11 * height / 2), z depth falloff (m), w max pixels
} smooth_;

const int kTaps = 10;

void main() {
    float d = texture(distanceMap, vUv).r;
    if (d <= 0.0) {
        outDistance = 0.0;
        return;
    }
    float pixels = clamp(smooth_.params.x * smooth_.params.y / d, 1.0, smooth_.params.w);
    float stride = pixels / float(kTaps);
    float sigma = max(pixels * 0.5, 0.5);
    float falloff = smooth_.params.z;
    float sum = 0.0;
    float weight = 0.0;
    for (int i = -kTaps; i <= kTaps; ++i) {
        float offset = float(i) * stride;
        float s = texture(distanceMap, vUv + smooth_.step.xy * offset).r;
        if (s <= 0.0)
            continue;
        float dz = s - d;
        float w = exp(-offset * offset / (2.0 * sigma * sigma)) * exp(-dz * dz / (2.0 * falloff * falloff));
        sum += s * w;
        weight += w;
    }
    outDistance = weight > 0.0 ? sum / weight : d;
}
