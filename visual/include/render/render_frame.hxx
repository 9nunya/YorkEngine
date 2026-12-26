#ifndef YORK_RENDER_FRAME_HXX
#define YORK_RENDER_FRAME_HXX

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <glm/glm.hpp>

#include "render/resource_id.hxx"
#include "fluid/liquid_world.hxx"
#include "types/animation_data.hxx"
#include "types/light.hxx"
#include "types/texture_data.hxx"
#include "types/ui_draw.hxx"
#include "types/vertex.hxx"

namespace york::render {
    // GPU instance binding for mesh batches, shared by camera and shadow draws.
    struct MeshInstanceData {
        glm::mat4 model;
        glm::vec4 wind; // gust, phase, rock, reserved (wind.glsl)
    };

    // Something (blood, mud, water) landing on a MeshPart, laid into its
    // UV-space stain atlas (StainAtlases). `localPoint` is in the item's
    // model space, the same space as the vertices drawn that frame; `radius`
    // is in metres. `color` is the deposit's linear albedo, `amount` (0..1)
    // the coverage it adds at its centre, `wetness` (0..1) how wet it is.
    struct StainImpact {
        glm::vec3 localPoint{0.0f};
        float radius{0.0f};
        glm::vec3 color{0.0f};
        float amount{0.0f};
        float wetness{0.0f};
        // How it dries. `residue` (0..1) is the share of its coverage that is
        // left once dry (0: it evaporates and the stain goes, as water does;
        // 1: it stays, as blood does). `clot` (0..1) how far a dried stain
        // darkens and browns (blood clotting). `dryRate` is the wetness it
        // loses per second on bare skin (0.09: dry in about 11 s); the
        // part's absorbency slows it. Wetness only falls; what the stain
        // shows follows it, so a stain dries the same however often the
        // atlas is updated.
        float residue{1.0f};
        float clot{0.0f};
        float dryRate{0.09f};
    };

    // The two images wounds are cut from (wounds.glsl): `filter`, the light the
    // surface still returns (alpha: height, half is flat), and `flesh`, what
    // covers it (premultiplied; alpha: gloss). Both sRGB.
    struct WoundSheet {
        types::ImageData filter;
        types::ImageData flesh;
    };

    // One cell of a sheet laid on a part's resting surface. Lengths in metres
    // (model units times the part's Size), directions unit length.
    struct WoundMark {
        glm::vec3 centre{0.0f};
        glm::vec2 halfSize{0.0f};
        glm::vec3 across{1.0f, 0.0f, 0.0f};
        glm::vec3 down{0.0f, -1.0f, 0.0f};
        float depth{0.0f};                    // how far in and out it reaches
        glm::vec4 cell{0.0f, 0.0f, 1.0f, 1.0f}; // corner and size on the sheet
        float amount{1.0f};
        float wetness{1.0f};
        float relief{0.0f};                   // height of the sheet's full range
    };

    // Every wound a part has (WoundAtlases). Never changed once published: a
    // change is a new layer with a new revision.
    struct WoundLayer {
        uint64_t surface{};  // unique to the part
        uint64_t revision{};
        std::shared_ptr<const WoundSheet> sheet;
        // One per mesh primitive, each with its own uv0 space: its marks in
        // order, and the triangles any of them touches.
        struct Surface {
            uint32_t resolution{};
            std::vector<WoundMark> marks;
            std::vector<uint32_t> indices;
        };
        std::vector<Surface> surfaces;
    };

    // A skinned mesh at rest, for the GPU to deform. The renderer uploads it
    // once and keeps it while items name it, so it never changes once
    // published: a change is a new one with a new key.
    struct SkinBind {
        uint64_t key{}; // unique, nonzero
        std::shared_ptr<const void> owner; // of what the spans point at
        std::span<const types::Vertex> vertices;
        std::span<const types::SkinVertex> influences; // one per vertex
        // Vertices hidden under a garment, one byte each; empty: none.
        std::vector<uint8_t> hidden;
    };

    // Borrowed, CPU-only description of one image to render. Its spans must
    // remain valid until VisualEngine::renderFrame returns.
    struct RenderItem {
        MeshId mesh;
        glm::mat4 worldTransform{1.0f};
        std::optional<MaterialId> materialOverride;
        bool visible{true};
        // Tint multiplied into the material's base color.
        glm::vec4 color{1.0f};
        // Negative uses the asset material; 0..1 overrides surface roughness.
        float roughnessOverride{-1.0f};
        // CPU-skinned vertices replacing the mesh's own vertex buffer for
        // this frame (same count and order; the mesh's indices and
        // primitives still apply). Empty for a static mesh.
        std::span<const types::Vertex> deformedVertices;
        // Or the same worked out on the GPU: the mesh at rest, this frame's
        // matrix per joint, and a sphere round the result (model space).
        std::shared_ptr<const SkinBind> skin;
        std::span<const glm::mat4> skinMatrices;
        glm::vec4 skinBounds{0.0f};
        // How many vertices it brings of its own this frame; 0: the mesh's.
        [[nodiscard]] std::size_t ownVertices() const noexcept {
            return skin != nullptr ? skin->vertices.size() : deformedVertices.size();
        }
        [[nodiscard]] bool deforms() const noexcept { return ownVertices() != 0; }
        // Its stain atlas (StainAtlases), keyed by a surface id unique to the
        // part; 0 = none. Sampled at uv0. The atlas is resolution^2 texels
        // (0 disables it); absorbency (0..1) is how much wetness wicks and
        // spreads, and how dark a soaked surface turns.
        uint64_t stainSurface{0};
        uint32_t stainResolution{0};
        float stainAbsorbency{0.0f};
        // This frame only: wipe the atlas first, then lay these impacts.
        bool stainClear{false};
        std::span<const StainImpact> stainImpacts;
        // Images laid on its surface (WoundAtlases), under the stains.
        std::shared_ptr<const WoundLayer> wounds;
        // An open water surface (WaterBody): it reflects only the sky (a
        // reflection that would point below the horizon is folded up, so a
        // steep wave never shows the ground the sky model paints there).
        bool waterSurface{false};
        // Publisher promises stable mesh/bounds and no new skinning or stain
        // residency until it changes spatialRevision.
        bool stableSpatialBounds{false};
        // The same nonzero value for the same part every frame, so its motion
        // since the last one can be drawn. 0: it blurs with the scenery.
        uint64_t motionKey{0};
    };

    // Many copies of one mesh in one draw (trees, grass). Opaque and
    // alpha-masked materials only. `windSway` bends the upper part of each
    // copy with the wind: metres of tip movement per m/s, for a plant
    // `plantHeight` metres tall (0 = rigid). `flutter` shakes the outer
    // branches and tips (metres per m/s); `swayFrequency` is how fast the
    // whole plant rocks (Hz; 0 for the default).
    // One grass clump as the GPU keeps it: 32 bytes where a model matrix is
    // 64, and the whole clump is rebuilt in the vertex shader from these.
    // Tiles of them are uploaded once and stay resident (see InstanceBatch).
    struct alignas(16) GrassClump {
        glm::vec4 positionYaw{}; // root position (m), yaw (rad)
        float spread{};          // horizontal scale of the clump mesh
        float height{};          // vertical scale
        // 0..1, ascending through a tile's list: distance LOD keeps the
        // lowest ranks, so the clumps that survive far out are a prefix.
        float rank{};
        // Bits 0-7: index into GrassFrameData::tints. Bits 8-15: blood that
        // has landed on the clump and stays (0..255, GrassInstance stains).
        uint32_t tint{};
    };
    static_assert(sizeof(GrassClump) == 32);

    // Per-frame grass state the grass programs read from the frame uniforms:
    // colours by tint index (0-3 grass, 4-7 flowers) and what is pressing
    // the grass flat or staining it right now. Kept out of the resident
    // clumps so trampling and recolouring never re-upload a tile.
    struct GrassFrameData {
        static constexpr std::size_t kMaxTouches = 16;
        std::array<glm::vec4, 8> tints{};
        std::array<glm::vec4, kMaxTouches> touch{};     // xyz position, w radius
        std::array<glm::vec4, kMaxTouches> touchInfo{}; // script: pressure/blood/0/0; collider: half-axis/radius
        uint32_t touchCount{};
    };

    struct InstanceBatch {
        MeshId mesh;
        std::span<const glm::mat4> transforms;
        std::optional<MaterialId> materialOverride;
        glm::vec4 color{1.0f};
        float windSway{0.0f};
        float plantHeight{1.0f};
        float flutter{0.0f};
        float swayFrequency{0.0f};
        bool castsShadows{true};
        // Which shadow cascades it is drawn into (bit 0 the nearest, 8 m or
        // so): small dense things like grass only shade what is close.
        uint32_t shadowCascades{0xFu};
        // Grass and ground foliage: drawn with the lean grass programs (no
        // normal/metallic/occlusion maps, a single-tap shadow) instead of the
        // hero PBR shader, because alpha-masked blades overdraw heavily. A
        // grass batch draws `grassClumps` instead of `transforms`.
        bool grassShader{false};
        bool canopyWind{false};
        // Only for solid clumps. Cutout petals and foliage need alpha testing.
        bool opaqueClumps{false};
        // The whole (rank-sorted) clump list of one grass tile and kind. The
        // renderer uploads it once under `residentKey` and keeps it on the GPU
        // while batches keep naming that key; a rebuilt tile gets a new key.
        std::span<const GrassClump> grassClumps;
        uint64_t residentKey{};
        // How many of them to draw: the prefix whose ranks the nearest point
        // of the tile can keep. The vertex shader thins the rest per clump.
        uint32_t grassCount{};
        // x: radius squared (m^2) inside which every clump is kept, y: least
        // fraction kept far out, z: kept-fraction scale for this list (its
        // generated density relative to full), w: 1 = colour every clump with
        // tint 1 (flower stems) rather than its own tint.
        glm::vec4 grassLod{};
        // Cheaper mesh for the shadow pass (grass shadows are noise-scale).
        std::optional<MeshId> shadowMesh;
        // Bounding sphere of the tile (xyz centre, w radius, wind included),
        // for culling it per shadow cascade without touching its clumps.
        glm::vec4 grassBounds{};
        // This frame's tints and trampling (owned by the producer, valid for
        // the frame).
        const GrassFrameData *grassFrame{};
        // Drawn into the shadow maps only (liquid drops: their surface is
        // drawn by the fluid renderer, their shadows still come from here).
        bool shadowOnly{false};
    };

    // One particle of a liquid as the fluid renderer reads it: the element
    // of its particle storage buffer (std430, read by vertex pulling), so a
    // GPU solver can write the same layout straight into that buffer.
    struct alignas(16) FluidParticle {
        glm::vec4 positionRadius{}; // world position (m), drawn radius (m)
        glm::vec4 velocity{};       // world velocity (m/s), w unused
    };
    static_assert(sizeof(FluidParticle) == 32);

    // Liquid lying on a surface (YorkFluid's surface layer): a film whose
    // outline the renderer grows from `params.x`, so every stain differs.
    struct alignas(16) FluidStain {
        glm::vec4 positionRadius{};   // world centre (m), radius across (m)
        glm::vec4 normalThickness{};  // surface normal, film thickness now (m)
        glm::vec4 alongElongation{};  // unit direction in the surface it was going, length / width (>= 1)
        glm::vec4 params{};           // x seed 0..1, y dryness 0..1, z run down a wall (m), w splash 0..1
    };
    static_assert(sizeof(FluidStain) == 64);

    // A length of liquid between two points (m, World), `a` and `b`, each with
    // the liquid's radius there in w. In the air (FluidDraw::threads) params
    // is x the radius of the neck between them, y a seed 0..1. On a surface
    // (FluidDraw::trails) w is half the width, and params x, y the film's depth
    // at a and at b (m), z 0 fresh .. 1 dry, w how far along the trail a is (m).
    struct FluidSegment {
        glm::vec4 a{0.0f};
        glm::vec4 b{0.0f};
        glm::vec4 params{0.0f};
    };
    static_assert(sizeof(FluidSegment) == 48);

    // A corner of a triangle of a liquid's sheet (FluidDraw::sheets).
    struct FluidSheetVertex {
        glm::vec4 position{0.0f}; // World (m), w the liquid's depth there (m)
        glm::vec4 normal{0.0f};   // w 0 torn .. 1 whole
    };
    static_assert(sizeof(FluidSheetVertex) == 32);

    // One particle: a picture facing the camera (particle.frag draws it from
    // its kind and seed), drawn out along `stretch`.
    struct ParticleSprite {
        glm::vec4 position{0.0f}; // World (m), w its radius (m)
        glm::vec4 stretch{0.0f};  // World (m) from its middle to its end; w its turn (radians)
        glm::vec4 color{1.0f};    // linear; w opacity
        glm::vec4 look{0.0f};     // x kind, y seed 0..1, z share of its life gone, w 0 covers .. 1 only adds light
        glm::vec4 light{1.0f};    // x how much it takes the scene's light, y glow (times the colour), z softness (m) against surfaces, w free
    };
    static_assert(sizeof(ParticleSprite) == 80);

    // A corner of a ribbon's triangles: trails of particles and of blades.
    struct ParticleRibbonVertex {
        glm::vec4 position{0.0f}; // World (m), w across it -1..1
        glm::vec4 color{1.0f};    // linear; w opacity
        glm::vec4 look{0.0f};     // x kind, y seed, z along it 0 newest .. 1 oldest, w as ParticleSprite::look
        glm::vec4 light{1.0f};    // as ParticleSprite::light
    };
    static_assert(sizeof(ParticleRibbonVertex) == 64);

    // A body of liquid drawn as one continuous surface (screen-space fluid:
    // the particles are splatted as ellipsoids, their depth smoothed into a
    // surface and shaded as a liquid). The look is physical, so any liquid
    // is a set of numbers:
    //   absorption   Beer-Lambert extinction per metre per channel: light
    //                through `t` metres keeps exp(-absorption * t). Water
    //                ~(0.45, 0.06, 0.03), blood ~(30, 600, 600).
    //   albedo       the colour a liquid shows lit from inside: an opaque one
    //                (opacity 1: mud, paint) or a turbid one as it deepens
    //                (linear).
    //   scattering   per metre: how fast a turbid liquid (blood, milk) turns
    //                from see-through into its own lit albedo with depth;
    //                0 for a clear one (water).
    //   opacity      0 a clear liquid (only absorption tints what is behind)
    //                .. 1 an opaque one (diffuse albedo).
    //   roughness    of the surface (sharp sky reflections at 0).
    //   reflectance  F0 at normal incidence (~0.02 for water and blood).
    //   ior          index of refraction (water 1.33, blood ~1.35): what is
    //                behind is bent by Snell's law at the surface, as far as
    //                the liquid is thick, so a thin film barely moves it.
    //   smoothing    filter radius in particle radii (more: one smooth sheet).
    //   stretch      the shutter (s): a drop on its own is drawn swept along
    //                its motion for this long (motion blur), so a fast one is
    //                a line or a capsule and a slow one a round drop.
    //   maxStretch   longest a drop's semi-axis gets, in drawn radii.
    // Every drop is drawn as an ellipsoid shaped by its neighbours
    // (FluidAnisotropy): a stream is a filament, a sheet flat.
    //   castShadows  its drops darken the sun's nearest shadow cascades.
    // Its drops are either `particles` (from the CPU), or, with `run` set,
    // the run of material `run` in the renderer's own GPU liquid
    // (RenderFrame::liquid, fluid::LiquidWorld): drawn straight from the
    // solver's buffers, `radius` the drawn radius of one at rest (m),
    // `radiusScale` its drawn radius over the solver's, and the screen it
    // covers taken from the liquid's bounds.
    //   spray        with `run` set, also its spray (the GPU liquid's spray
    //                tier, drawCommands() entry kSprayDraws + run): every
    //                droplet an analytic sphere swept along its motion for
    //                `stretch`, lit like the surface, after it.
    // and for the liquid that has landed and lies on surfaces (with `run`
    // set, its pools in the GPU surface layer, material `run`; `stains`: its
    // wall runs):
    //   surfaceFilm  m of film a wet surface keeps (its pools' outline).
    //   surfacePool  m a pool stands at (its spots' size).
    //   driedColor   the residue's colour once dry (linear).
    //   wetting      0..1: how much the surface under it darkens, soaked.
    //   iridescence  0..1: a thin-film rainbow in its reflection (oil).
    struct FluidDraw {
        static constexpr int32_t kCpu = -1;
        std::span<const FluidParticle> particles;
        std::span<const FluidStain> stains;
        std::span<const FluidSegment> threads; // in the air
        std::span<const FluidSegment> trails;  // over surfaces
        std::span<const FluidSheetVertex> sheets; // triangles
        int32_t run{kCpu};
        float radius{0.0f};
        float radiusScale{1.0f};
        float surfaceFilm{0.0002f};
        float surfacePool{0.003f};
        glm::vec3 driedColor{0.1f};
        float wetting{0.0f};
        float iridescence{0.0f};
        float maxStretch{12.0f};
        glm::vec3 absorption{0.45f, 0.06f, 0.03f};
        float opacity{0.0f};
        glm::vec3 albedo{0.5f};
        float roughness{0.05f};
        float scattering{0.0f};
        float reflectance{0.02f};
        float ior{1.33f};
        float smoothing{2.5f};
        float stretch{1.0f / 120.0f};
        bool castShadows{false};
        bool spray{false};
    };

    // A full-screen vignette drawn over the finished scene: from `radius`
    // (0 at the centre, 1 at the corners) over `softness` the edges are
    // blurred by `blur` and tinted toward `color` by `intensity` (all 0..1).
    // `color` is sRGB, as an Instance's Color3 is.
    struct ScreenVignette {
        glm::vec3 color{0.0f};
        float intensity{0.0f};
        float radius{0.45f};
        float softness{0.45f};
        float blur{0.0f};
    };

    // How edges are smoothed. TAA jitters the projection by a sub-pixel
    // each frame and accumulates the samples into a reprojected history (it
    // also upsamples a render-scaled scene); FXAA is a single-frame
    // edge-directed blur for GPUs or scenes where history is unwelcome.
    enum class AntiAliasing : uint8_t { None = 0, FXAA = 1, TAA = 2 };

    // How the HDR scene becomes the displayed image. The defaults keep the
    // look of scenes lit for the old fixed-exposure pipeline.
    struct PostProcessSettings {
        // Linear multiplier on radiance with auto exposure off.
        float exposure{1.0f};
        // Adapt exposure to the scene's average luminance, like an eye.
        bool autoExposure{false};
        // Stops (EV) added to either mode: +1 doubles the brightness.
        float exposureCompensation{0.0f};
        // Auto exposure limits, as exposure multipliers.
        float minExposure{1.0f / 16.0f};
        float maxExposure{64.0f};
        // How fast auto exposure follows, per second (1 - e^(-rate * dt)).
        float adaptationRate{1.5f};
        // How much of the image is bloom (0..1, mixed in before exposure).
        float bloomIntensity{0.04f};
        // Upsample filter radius in screen heights; wider is softer.
        float bloomRadius{0.004f};
        // Shafts of sunlight through gaps between leaves, blades and
        // clouds (screen space, from the sky around the sun). 0 is off.
        float sunRays{0.0f};
        // 0..1: how far the shafts reach across the screen.
        float sunRayLength{0.65f};
        // Depth of field: sharp within inFocusRadius of focusDistance
        // (metres); nearBlur / farBlur (0..1) scale how blurred things in
        // front and behind get, up to maxBlur (fraction of screen height).
        // farBlur alone softens a whole distant map.
        float focusDistance{10.0f};
        // Focus on whatever is at the centre of the screen (smoothly, like
        // a camera's autofocus) instead of focusDistance.
        bool autoFocus{false};
        float inFocusRadius{4.0f};
        float nearBlur{0.0f};
        float farBlur{0.0f};
        float maxBlur{0.012f};
        // Camera motion blur: the shutter, as a fraction of the frame time
        // (0.5 is a 180 degree shutter). 0 is off.
        float motionBlur{0.0f};
        // The film look (FilmEffect): a softer curve that lets bright colours
        // fade to white, a grade, and grain. filmStrength 0 is the plain curve.
        float filmStrength{0.0f};
        float filmContrast{1.0f};
        float filmSaturation{1.0f};
        float filmWarmth{0.0f};
        float filmGrain{0.0f};
        // Screen-space ambient occlusion: how strongly nearby geometry
        // darkens the sky light (0 off, 1 full), within aoRadius metres.
        float ambientOcclusion{0.0f};
        float aoRadius{1.2f};
        // Screen-space reflections on smooth and wet surfaces (0 off).
        float reflections{1.0f};
        AntiAliasing antiAliasing{AntiAliasing::None};
        // TAA: how much of the previous frames is kept (0.8 lively .. 0.95
        // smooth); and the sharpening that wins back what the resolve softens.
        float taaFeedback{0.9f};
        float aaSharpness{0.3f};
    };

    // Physically based sky, sun, moon, stars, height fog with volumetric
    // light, and volumetric clouds. Off by default: a frame without a sky
    // keeps the clear colour and flat ambient light. Distances are metres.
    // A grid of baked light probes: for each lamp, how its light arrives at
    // every probe after bouncing, at intensity 1 and white.
    struct ProbeVolume {
        glm::uvec3 size{0};
        glm::vec3 origin{0.0f};
        float spacing{1.0f};
        struct Lamp {
            // The frame light within a hand's breadth of here drives it.
            glm::vec3 position{0.0f};
            // Per probe (x fastest, then y, then z), per colour channel:
            // irradiance = x + dot(yzw, normal).
            std::vector<std::array<glm::vec4, 3>> probes;
        };
        std::vector<Lamp> lamps;
    };

    struct SkySettings {
        bool enabled{false};
        // Toward the sun / moon. Illuminance matches the sun light's
        // intensity, so the sky's brightness agrees with the scene's.
        glm::vec3 sunDirection{0.0f, 1.0f, 0.0f};
        float sunIlluminance{3.0f};
        glm::vec3 sunTint{1.0f};
        float sunAngularRadius{0.00465f};
        glm::vec3 moonDirection{0.0f, -1.0f, 0.0f};
        float moonIlluminance{0.01f};
        float moonAngularRadius{0.0045f};
        // 0 new moon .. 1 full.
        float moonPhase{1.0f};
        float starIntensity{0.0f};
        // Scales of air (blue sky) and aerosol (haze, sun halo) scattering.
        float rayleigh{1.0f};
        float mie{1.0f};
        float mieAnisotropy{0.8f};
        glm::vec3 groundAlbedo{0.3f};
        // How much the sky lights surfaces (diffuse and reflections).
        float ambientIntensity{1.0f};
        // Exponential height fog: density at baseHeight, falling off by
        // e^(-falloff * metres above it).
        float fogDensity{0.0f};
        float fogHeightFalloff{0.05f};
        float fogBaseHeight{0.0f};
        float fogAnisotropy{0.6f};
        glm::vec3 fogAlbedo{1.0f};
        // Sun shafts through the fog, shadowed by the shadow map.
        float volumetricStrength{1.0f};
        float volumetricDistance{250.0f};
        // How brightly the fog glows in lamp light (1 = as much as it
        // scatters; more stands in for the damp, dirty air round a lamp).
        float lampGlow{1.0f};
        std::shared_ptr<const ProbeVolume> probes;
        float probeStrength{1.0f};
        // Rained on: how wet surfaces under the open sky are, and how hard
        // it is raining on the puddles.
        float wetness{0.0f};
        float rain{0.0f};
        bool clouds{false};
        float cloudCover{0.45f};
        float cloudDensity{0.6f};
        float cloudAltitude{1500.0f};
        float cloudThickness{1800.0f};
        glm::vec3 cloudColor{1.0f};
        // Where the wind has carried the clouds.
        glm::vec2 cloudOffset{0.0f};
        glm::vec3 wind{0.0f};
        float gustiness{0.5f};
        // Seconds, for anything that moves on its own (twinkle, gusts).
        float time{0.0f};
    };

    struct RenderCamera {
        glm::mat4 view{1.0f};
        glm::mat4 projection{1.0f};
    };

    // Rain on the scene: how soaked surfaces are, how hard it is raining
    // (puddle ripples). Liquid standing on the ground is the GPU liquid's
    // surface layer (fluid/surface_layer.hxx), not the weather's.
    struct WeatherFrameData {
        float wetness{0.0f};
        float rain{0.0f};
        float time{0.0f};
    };

    struct RenderFrame {
        RenderCamera camera;
        glm::vec3 ambientColor{0.08f, 0.08f, 0.08f};
        std::span<const RenderItem> items;
        std::span<const InstanceBatch> instanced;
        // Liquids, each drawn as one surface after the transparent pass.
        std::span<const FluidDraw> fluids;
        // Particles, furthest first, and ribbons (triangles).
        std::span<const ParticleSprite> particles;
        std::span<const ParticleRibbonVertex> ribbons;
        // This frame's commands for the renderer's GPU liquid (what the
        // FluidDraws with a run draw), applied before the frame can be
        // skipped; stepped before the shadow pass.
        const fluid::LiquidFrame *liquid{};
        // Alpha blended items should be supplied back-to-front. Opaque and
        // masked materials are depth tested and can be in any order.
        std::span<const types::Light> lights;
        // Drawn in order over the scene, after everything else in it.
        std::span<const ScreenVignette> vignettes;
        PostProcessSettings post;
        SkySettings sky;
        WeatherFrameData weather;
        // Set by the renderer, not the caller: with TAA, `camera.projection`
        // carries a sub-pixel jitter; this is the same projection without it
        // (what history reprojection and camera-relative maths should use).
        glm::mat4 projectionUnjittered{1.0f};
        bool jittered{false};
        // The 2D UI, drawn last over the scene and its vignettes. Its texture
        // uploads are taken even when the frame is skipped.
        const types::UiDrawData *ui{};
        // Only this prefix belongs to a persistent publisher. Any suffix
        // (for example freshly selected terrain) remains uncached. Zero
        // revision opts out. A revision identifies one immutable set of
        // stable bounds and item slots, not a render-frame sequence number.
        std::size_t indexedScenePrefix{};
        std::uint64_t spatialRevision{};
    };
}

#endif // YORK_RENDER_FRAME_HXX
