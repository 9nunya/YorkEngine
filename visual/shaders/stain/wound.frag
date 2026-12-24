#version 450

// Lays a part's wounds, in order, into its wound atlas (WoundAtlases): each
// is a cell of an image sheet projected onto the resting surface.
layout(location = 0) in vec3 vPosition;
layout(location = 1) in vec3 vNormal;

struct Mark {
    vec4 centre;  // metres, w half the width
    vec4 across;  // unit, w half the height
    vec4 down;    // unit, w how deep it reaches
    vec4 cell;    // uv corner and size on the sheet
    vec4 look;    // x amount, y wetness, z relief (metres at the sheet's full height)
};
layout(std430, set = 0, binding = 0) readonly buffer Marks { Mark marks[]; };
layout(set = 0, binding = 1) uniform sampler2D filterSheet;
layout(set = 0, binding = 2) uniform sampler2D fleshSheet;

layout(push_constant) uniform Push {
    vec4 scale;
    vec2 offset;
    uint first;
    uint count;
} push;

layout(location = 0) out vec4 outFilter;
layout(location = 1) out vec4 outFlesh;

const float kWoundHeight = 0.016; // wounds.glsl

void main() {
    vec3 n = dot(vNormal, vNormal) > 1.0e-12 ? normalize(vNormal) : vec3(0.0);
    vec3 dx = dFdx(vPosition), dy = dFdy(vPosition);
    vec3 light = vec3(1.0), flesh = vec3(0.0);
    float height = 0.0, wet = 0.0;
    for (uint i = 0u; i < push.count; ++i) {
        Mark m = marks[push.first + i];
        vec3 d = vPosition - m.centre.xyz;
        vec2 half2 = vec2(m.centre.w, m.across.w);
        vec2 at = vec2(dot(d, m.across.xyz), dot(d, m.down.xyz)) / half2;
        if (abs(at.x) >= 1.0 || abs(at.y) >= 1.0) continue;
        vec3 out3 = cross(m.down.xyz, m.across.xyz);
        // Only the side that was hit, fading where the surface turns away.
        float share = smoothstep(0.05, 0.4, dot(n, out3)) * smoothstep(1.0, 0.7, abs(dot(d, out3)) / m.down.w);
        if (share <= 0.0) continue;
        vec2 uv = m.cell.xy + (at * 0.5 + 0.5) * m.cell.zw;
        vec2 toUv = 0.5 * m.cell.zw / half2;
        vec2 gx = vec2(dot(dx, m.across.xyz), dot(dx, m.down.xyz)) * toUv;
        vec2 gy = vec2(dot(dy, m.across.xyz), dot(dy, m.down.xyz)) * toUv;
        vec4 f = textureGrad(filterSheet, uv, gx, gy);
        vec4 c = textureGrad(fleshSheet, uv, gx, gy);
        float amount = m.look.x * share;
        // Less of a wound lets more light by, as less pigment would.
        vec3 through = pow(max(f.rgb, vec3(1.0e-4)), vec3(amount));
        light *= through;
        flesh = flesh * through + c.rgb * amount;
        height += (f.a * 2.0 - 1.0) * m.look.z * amount;
        float gloss = c.a * amount;
        wet = wet * (1.0 - gloss) * through.r + gloss * m.look.y; // what hides the skin hides its shine
    }
    outFilter = vec4(light, clamp(height / kWoundHeight + 0.5, 0.0, 1.0));
    outFlesh = vec4(flesh, wet);
}
