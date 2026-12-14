#version 450

// Depth only: a drop's outline seen from the light in the shadow cascade
// (fluid_shadow.vert).
layout(location = 0) in vec2 vPlane;
layout(location = 1) flat in vec3 vOutline;

void main() {
    vec2 p = vPlane;
    if (vOutline.x * p.x * p.x + 2.0 * vOutline.y * p.x * p.y + vOutline.z * p.y * p.y > 1.0)
        discard;
}
