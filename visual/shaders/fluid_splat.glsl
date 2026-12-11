// Shared by the liquid particle splats (fluid renderer): one camera-facing
// quad per particle, drawn instanced, an ellipse stretched along a moving
// drop's motion across the screen, read in the fragment shader as the front
// of a sphere (an ellipsoid for a streak).

layout(push_constant) uniform Splat {
    mat4 view;
    mat4 projection;
    vec4 params; // x stretch (s), y thickness scale, z longest streak (radii), w unused
} splat;

// The view-space point of the drop's front surface under this fragment, and
// how much of the drop lies behind it (its half thickness there), or false
// outside the ellipse.
bool splatSurface(vec2 corner, vec3 center, float radius, vec2 axis, float along, out vec3 surface,
                  out float half_) {
    float d2 = dot(corner, corner);
    if (d2 > 1.0)
        return false;
    half_ = sqrt(1.0 - d2) * radius;
    vec2 side = vec2(-axis.y, axis.x);
    // Toward the camera is +z in view space.
    surface = center + vec3(axis * (corner.x * along) + side * (corner.y * radius), half_);
    return true;
}
