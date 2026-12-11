#version 450

// One triangle that covers the target; no vertex buffer. vUv (0, 0) is the
// image's first texel when the viewport has a top-left origin. It lies on
// the far plane (depth 1): the sky, depth tested, then only covers pixels no
// geometry wrote; passes without a depth test do not care.
layout(location = 0) out vec2 vUv;

void main() {
    vec2 corner = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    vUv = corner;
    gl_Position = vec4(corner * 2.0 - 1.0, 1.0, 1.0);
}
