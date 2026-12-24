// The engine frame set (set 0). Mirrors render::FrameUniforms (std140).
struct LightData {
    vec4 positionType;
    vec4 directionRange;
    vec4 colorIntensity;
    vec4 spotAndShadow;
};

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 view;
    mat4 projection;
    mat4 lightViewProj;
    vec4 cameraPosition;
    vec4 ambientColor;
    uvec4 counts;
    LightData lights[16];
    mat4 inverseViewProjection;
    vec4 sunDirection;
    vec4 sunColor;
    vec4 moonDirection;
    vec4 moonParams;
    vec4 atmosphere;
    vec4 groundAlbedo;
    vec4 fog;
    vec4 fogAlbedo;
    vec4 clouds;
    vec4 cloudExtra;
    vec4 wind;
    vec4 cloudColor;
    mat4 cascadeViewProj[4];
    // x: world size of one shadow texel, y: cascade radius.
    vec4 cascadeParams[4];
    // Grass tints and contact footprints. A scripted press carries
    // pressure/blood in touchInfo.xy. A collider carries its half-axis
    // in touchInfo.xyz and radius in touchInfo.w.
    vec4 grassTint[8];
    vec4 grassTouch[16];
    vec4 grassTouchInfo[16];
    // Weather: x wetness 0..1, y rain 0..1, z time (s), w 1 when the liquid
    // stain map (set 0 binding 3: the GPU liquid's pools and residue on the
    // ground, linear colour and amount) is in use. liquidStainArea: xy world
    // x/z of texel 0, z 1 / map width in metres, w metres per texel.
    vec4 weather;
    vec4 liquidStainArea;
    // Shadow tiles of the point and spot lights (lamp_shadow.glsl).
    mat4 lampViewProj[16];
    vec4 lampParams[16];
    // Light probes (light_probes.glsl): xyz the first one, w strength (0 none);
    // xyz how many along each axis, w 1 / their spacing.
    vec4 probeOrigin;
    vec4 probeSize;
} ubo;

// Where cascade `c`'s [0,1] shadow uv lands in the 2x2 atlas.
vec2 shadowAtlasUv(int c, vec2 uv) {
    return uv * 0.5 + vec2(float(c & 1), float(c >> 1)) * 0.5;
}
