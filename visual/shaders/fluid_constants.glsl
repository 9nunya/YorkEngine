// The fluid renderer's push constants (FluidRenderer::LiquidConstants), one
// block for every liquid pass. What each pass reads:
//   absorption  rgb Beer-Lambert extinction per metre, w opacity
//   albedo      rgb lit colour (linear), w roughness
//   surface     x index of refraction, y reflectance (F0), z scattering per metre,
//               w the liquid's drop radius (m)
//   screen      x 1 / width, y 1 / height, z pixels per metre at 1 m,
//               w radius (pixels) under which a drop is a sprite
//   motion      x, y unused, z the
//               pass (particles: 0 surface depth, 1 thickness, 2 sprites;
//               filter: 0 a 1D pass, 1 the 2D clean-up), w filter sigma (m)
//   narrow      xy the 1D pass's step (pixels), z depth range (m), w edge
//               pull (m); the opaque pass: z P[2][2], w P[3][2]
//   copied      the uv rectangle of the scene copied (xy min, zw max)
layout(push_constant) uniform LiquidConstants {
    vec4 absorption;
    vec4 albedo;
    vec4 surface;
    vec4 screen;
    vec4 motion;
    vec4 narrow;
    vec4 copied;
} c;
