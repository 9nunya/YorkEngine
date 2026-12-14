#version 450

// A liquid's drops in a sun shadow cascade (fluid renderer): each drop's
// ellipsoid (FluidEllipsoid, the anisotropy pre-pass) as its outline seen
// from the light, an ellipse in the plane facing it, pulled from the storage
// buffer. A filament casts a thin line, a sheet a broad patch.
struct FluidEllipsoid {
    vec4 centreRadius;
    vec4 axes[3];
};
layout(std430, set = 1, binding = 1) readonly buffer Ellipsoids {
    FluidEllipsoid ellipsoids[];
};

layout(push_constant) uniform Shadow {
    mat4 viewProj;
    vec4 towardLight; // xyz toward the light, w radius scale
} s;

layout(location = 0) out vec2 vPlane;            // the point in the light's plane (m)
layout(location = 1) flat out vec3 vOutline;     // the outline's inverse 2x2 (xx, xy, yy)

const vec2 kCorners[6] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
                                vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));

void main() {
    FluidEllipsoid e = ellipsoids[gl_InstanceIndex];
    vec2 corner = kCorners[gl_VertexIndex];
    vec3 L = normalize(s.towardLight.xyz);
    vec3 helper = abs(L.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 a = normalize(cross(helper, L));
    vec3 b = cross(L, a);
    // The outline: the ellipsoid's axes taken into the plane (a, b); its
    // 2x2 is the sum of their outer products.
    float xx = 0.0, xy = 0.0, yy = 0.0;
    for (int k = 0; k < 3; ++k) {
        vec2 q = vec2(dot(a, e.axes[k].xyz), dot(b, e.axes[k].xyz)) * e.axes[k].w * s.towardLight.w;
        xx += q.x * q.x;
        xy += q.x * q.y;
        yy += q.y * q.y;
    }
    float determinant = max(xx * yy - xy * xy, 1.0e-20);
    vOutline = vec3(yy, -xy, xx) / determinant;
    vec2 halfSize = sqrt(vec2(xx, yy));
    vPlane = corner * halfSize;
    gl_Position = s.viewProj * vec4(e.centreRadius.xyz + a * vPlane.x + b * vPlane.y, 1.0);
}
