#version 450

// The chart mask (StainAtlases): 1 on every texel a uv0 triangle covers.
// The update pass spreads stains only inside it and dilates them one texel
// into the gutter around it, so bilinear sampling at chart edges never
// pulls in the empty gutter.
layout(location = 0) out vec4 mask;

void main() {
    mask = vec4(1.0);
}
