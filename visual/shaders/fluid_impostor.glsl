// A drop drawn as a screen rectangle (fluid_particle.vert) and ray-cast in
// the fragment shader as the ellipsoid it is (FluidEllipsoid). Positions
// are in view space (+z toward the camera); the ray runs from the eye
// through the fragment with z = -1, so a distance along it in units of the
// ray is the forward distance.
layout(location = 0) in vec3 vRay;
layout(location = 1) flat in vec3 vCenter;
layout(location = 2) flat in vec3 vInverse0;
layout(location = 3) flat in vec3 vInverse1;
layout(location = 4) flat in vec3 vInverse2;
layout(location = 5) flat in vec3 vWorldCenter;
layout(location = 6) flat in float vShrink;
layout(location = 7) flat in float vWidth;

// Where the ray enters and leaves the drop (forward distances, m), the
// view-space normal where it enters, or false when it misses.
bool impostorHit(out float front, out float back, out vec3 normal) {
    mat3 inverse = transpose(mat3(vInverse0, vInverse1, vInverse2));
    vec3 origin = inverse * (-vCenter);
    vec3 direction = inverse * vRay;
    float a = dot(direction, direction);
    float b = dot(origin, direction);
    float c0 = dot(origin, origin) - 1.0;
    float discriminant = b * b - a * c0;
    if (discriminant < 0.0)
        return false;
    float root = sqrt(discriminant);
    front = (-b - root) / a;
    back = (-b + root) / a;
    if (back <= 0.0)
        return false;
    front = max(front, 0.0);
    // The unit ball's normal taken back to view space: inverse^T * u.
    vec3 u = origin + front * direction;
    normal = normalize(vInverse0 * u.x + vInverse1 * u.y + vInverse2 * u.z);
    return true;
}

// The NDC depth of a point `forward` metres in front of the camera.
float depthAtDistance(float forward) {
    return (ubo.projection[3][2] - ubo.projection[2][2] * forward) / forward;
}
