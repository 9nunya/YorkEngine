#version 450

// Screen motion since last frame, in uv. What nothing is drawn over keeps
// the cleared value, far above any real motion: only the camera moved there.
layout(location = 0) in vec4 vCurrent;
layout(location = 1) in vec4 vPrevious;
layout(location = 0) out vec2 outVelocity;

void main() {
    if (vPrevious.w <= 1.0e-4) {
        outVelocity = vec2(0.0);
        return;
    }
    vec2 moved = vCurrent.xy / vCurrent.w - vPrevious.xy / vPrevious.w;
    outVelocity = vec2(moved.x, -moved.y) * 0.5;
}
