// What the two reflection passes share: the surface a pixel reflects in and
// the way back from depth to view space.

layout(set = 0, binding = 1) uniform sampler2D depthMap;
layout(set = 0, binding = 2) uniform sampler2D surfaceMap;
layout(set = 0, binding = 3) uniform sampler2D skyMap;

layout(push_constant) uniform Reflection {
    vec4 projection;   // P[0][0], P[1][1], P[2][2], P[3][2]
    vec4 viewToWorld0; // columns of the camera rotation
    vec4 viewToWorld1;
    vec4 viewToWorld2;
    vec4 params;       // xy 1 / size, z frame, w sky light intensity
    vec4 params2;      // x strength, y max ray length (m), zw P[2].xy (the sub-pixel jitter)
} reflection;

vec3 octDecode(vec2 e) {
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) *
               vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

// Forward distance (metres, along -Z) of a depth-buffer sample.
float forwardDepth(float d) {
    // perspectiveRH_ZO: z = P[3][2] / (-d - P[2][2]) is negative in front of
    // the camera.
    return reflection.projection.w / (d + reflection.projection.z);
}

vec3 viewPosition(vec2 uv, float d) {
    float w = forwardDepth(d);
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) + reflection.params2.zw;
    return vec3(ndc.x * w / reflection.projection.x,
                ndc.y * w / reflection.projection.y, -w);
}

float reflectionRoughness(vec4 surface) {
    return clamp(fract(surface.b) / 0.96, 0.0, 1.0);
}

// Sharp screen hits on rough surfaces look like smeared noise: those pixels
// keep their prefiltered sky reflection, and most of a street is that rough.
// Under a hundredth nothing can be seen either; taken off the rest, so no
// line shows where the reflections stop.
float reflectionStrength(vec4 surface) {
    return max(surface.a * clamp(reflection.params2.x, 0.0, 2.0) *
               (1.0 - smoothstep(0.35, 0.75, reflectionRoughness(surface))) - 0.01, 0.0);
}

// The surface stores the world normal; the view basis turns it into the
// space the depth buffer lives in.
vec3 viewNormal(vec4 surface) {
    vec3 N = octDecode(surface.rg);
    return vec3(dot(reflection.viewToWorld0.xyz, N),
                dot(reflection.viewToWorld1.xyz, N),
                dot(reflection.viewToWorld2.xyz, N));
}

vec3 mirrorRay(vec3 incident, vec3 Nv) {
    vec3 ray = normalize(reflect(incident, Nv));
    // Relief can turn a mirror ray into the ground it left: graze it instead.
    float leaving = dot(ray, Nv);
    return leaving < 0.05 ? normalize(ray + Nv * (0.05 - leaving)) : ray;
}
