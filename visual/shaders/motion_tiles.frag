#version 450

// For motion_blur.frag: one texel per 24x24 pixels holding the fastest motion
// of a moving part in that block and those around it, so a pixel learns with
// one lookup whose streak could reach it.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outMotion;

layout(set = 0, binding = 3) uniform sampler2D velocityMap;

void main() {
    vec2 pixel = 1.0 / vec2(textureSize(velocityMap, 0));
    vec2 square = vec2(pixel.y / pixel.x, 1.0);
    vec2 fastest = vec2(0.0);
    float speed = 0.0;
    const int across = 18;
    for (int y = 0; y < across; ++y)
        for (int x = 0; x < across; ++x) {
            vec2 uv = vUv + (vec2(x, y) - 0.5 * float(across - 1)) * 4.0 * pixel;
            vec2 moved = textureLod(velocityMap, uv, 0.0).rg;
            // Above any real motion: nothing moved there but the camera.
            if (moved.x > 100.0)
                continue;
            float s = dot(moved * square, moved * square);
            if (s > speed) {
                speed = s;
                fastest = moved;
            }
        }
    outMotion = vec4(fastest, 0.0, 1.0);
}
