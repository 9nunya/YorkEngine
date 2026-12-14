// The quad every liquid particle pass draws round an ellipsoid (fluid
// renderer): the screen rectangle round its projection, and what the
// fragment shaders need to ray-cast it (fluid_impostor.glsl). Shared by
// fluid_particle.vert (the bulk's drops, from the anisotropy pre-pass) and
// fluid_spray.vert (spray droplets, shaped from their motion). Include after
// frame_uniforms.glsl and fluid_constants.glsl.
layout(location = 0) out vec3 vRay;               // view-space ray through this point (z = -1)
layout(location = 1) flat out vec3 vCenter;       // view space
layout(location = 2) flat out vec3 vInverse0;     // rows of the map from view space to the unit ball
layout(location = 3) flat out vec3 vInverse1;
layout(location = 4) flat out vec3 vInverse2;
layout(location = 5) flat out vec3 vWorldCenter;
layout(location = 6) flat out float vShrink;      // true volume over drawn volume
layout(location = 7) flat out float vWidth;       // narrowest half-width across the screen (m)

const vec2 kCorners[6] = vec2[](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
                                vec2(0.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0));
// The smallest semi-axis a drop is drawn with, in pixels.
const float kMinPixels = 0.7;

// Writes the outputs and gl_Position of corner gl_VertexIndex of the quad
// round the ellipsoid at world `centre` (view-space `center`, `forward` in
// front of the camera) with view-space unit axes `axis` and semi-axes `len`
// (m). No semi-axis is drawn under kMinPixels.
void emitEllipsoidQuad(vec3 centre, vec3 center, float forward, vec3 axis[3], vec3 len) {
    vec3 drawn = max(len, vec3(kMinPixels * forward / c.screen.z));
    vShrink = (len.x * len.y * len.z) / (drawn.x * drawn.y * drawn.z);

    // The view-space box round the ellipsoid: per view axis the half-extent
    // is the length of that row of (axes * lengths).
    mat3 shape = mat3(axis[0] * drawn.x, axis[1] * drawn.y, axis[2] * drawn.z);
    vec3 extent = vec3(length(vec3(shape[0].x, shape[1].x, shape[2].x)),
                       length(vec3(shape[0].y, shape[1].y, shape[2].y)),
                       length(vec3(shape[0].z, shape[1].z, shape[2].z)));
    // Its eight corners projected; none closer than a millimetre to the eye.
    vec2 lo = vec2(1.0e9);
    vec2 hi = vec2(-1.0e9);
    for (int k = 0; k < 8; ++k) {
        vec3 corner = center + extent * vec3((k & 1) != 0 ? 1.0 : -1.0, (k & 2) != 0 ? 1.0 : -1.0,
                                             (k & 4) != 0 ? 1.0 : -1.0);
        corner.z = min(corner.z, -1.0e-3);
        vec4 clip = ubo.projection * vec4(corner, 1.0);
        vec2 ndc = clip.xy / clip.w;
        lo = min(lo, ndc);
        hi = max(hi, ndc);
    }
    // A pixel round it, for the rasteriser's coverage rule.
    lo -= 2.0 * c.screen.xy;
    hi += 2.0 * c.screen.xy;
    vec2 ndc = mix(lo, hi, kCorners[gl_VertexIndex]);

    // The view ray through this corner at z = -1 (perspective, jitter
    // included): clip.xy = P[0][0], P[1][1] times x, y plus P[2].xy * z,
    // clip.w = -z.
    vRay = vec3((ndc + ubo.projection[2].xy) / vec2(ubo.projection[0][0], ubo.projection[1][1]), -1.0);
    vCenter = center;
    vInverse0 = axis[0] / drawn.x;
    vInverse1 = axis[1] / drawn.y;
    vInverse2 = axis[2] / drawn.z;
    vWorldCenter = centre;
    // The narrowest the ellipsoid is across the screen: the smaller
    // semi-axis of its outline (the 2x2 of shape * shape^T in x and y).
    float a = dot(vec3(shape[0].x, shape[1].x, shape[2].x), vec3(shape[0].x, shape[1].x, shape[2].x));
    float b = dot(vec3(shape[0].x, shape[1].x, shape[2].x), vec3(shape[0].y, shape[1].y, shape[2].y));
    float d = dot(vec3(shape[0].y, shape[1].y, shape[2].y), vec3(shape[0].y, shape[1].y, shape[2].y));
    float mid = 0.5 * (a + d);
    vWidth = sqrt(max(mid - sqrt(max(mid * mid - (a * d - b * b), 0.0)), 0.0));
    // The quad lies at the nearest point's depth (the fragment shaders
    // write their own), kept inside the clip volume.
    float nearest = max(forward - extent.z, 1.0e-3);
    float depth = clamp((ubo.projection[3][2] - ubo.projection[2][2] * nearest) / nearest, 0.0, 1.0);
    gl_Position = vec4(ndc, depth, 1.0);
}
