#version 450

// One texture per batch: the built-in white texture, an image, or a glyph
// atlas page (coverage in alpha).
layout(set = 0, binding = 0) uniform sampler2D uiTexture;

layout(push_constant) uniform Ui {
    vec4 transform; // see ui.vert
} ui;

layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;  // linear RGB, straight alpha
layout(location = 2) in vec4 vShape;  // xy: offset from the element centre, zw: its half size (UI px)
layout(location = 3) in vec4 vParams; // x: corner radius, y: stroke width, z: mode

layout(location = 0) out vec4 outColor;

const float kFill = 0.0;
const float kGlyph = 1.0;
const float kStroke = 2.0;

// Signed distance to a rounded rectangle, negative inside, in UI pixels.
float roundedBox(vec2 point, vec2 halfSize, float radius) {
    vec2 q = abs(point) - halfSize + radius;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
}

// Coverage of a pixel by the inside of a distance field, smoothed over one
// framebuffer pixel.
float inside(float distanceUi) {
    return clamp(0.5 - distanceUi * ui.transform.x, 0.0, 1.0);
}

vec3 toSrgb(vec3 linear) {
    return mix(linear * 12.92, 1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, linear));
}

void main() {
    vec4 texel = texture(uiTexture, vUv);
    float mode = vParams.z;
    vec4 color;
    if (mode > kGlyph - 0.5 && mode < kGlyph + 0.5) {
        color = vec4(vColor.rgb, vColor.a * texel.a);
    } else {
        float radius = min(max(vParams.x, 0.0), min(vShape.z, vShape.w));
        float distanceUi = roundedBox(vShape.xy, vShape.zw, radius);
        float coverage = inside(distanceUi);
        if (mode > kStroke - 0.5) {
            // A ring just inside the outline, vParams.y wide.
            coverage *= 1.0 - inside(distanceUi + max(vParams.y, 0.0));
            color = vColor;
        } else {
            color = vColor * texel;
        }
        color.a *= coverage;
    }
    if (color.a <= 0.0)
        discard;
    // A UNORM target is shown as sRGB, so it gets encoded values; an sRGB
    // target encodes on write.
    outColor = vec4(ui.transform.w > 0.5 ? color.rgb : toSrgb(max(color.rgb, 0.0)), color.a);
}
