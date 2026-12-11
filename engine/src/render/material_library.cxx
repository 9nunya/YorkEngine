#include "engine/render/material_library.hxx"
#include "engine/render/pbr_material_store.hxx"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include <glm/glm.hpp>

namespace york::engine {
    namespace {
        using glm::vec2;
        using glm::vec3;

        constexpr float kPi = 3.14159265358979323846f;

        // ---- tileable noise ------------------------------------------------
        // Every generator below samples on the unit square and must tile, so
        // all the lattice noise wraps its integer coordinates by a period.

        float hash(const glm::ivec2 c, const int period, const std::uint32_t salt) {
            // Wrap to the period so the lattice is seamless, then hash.
            const std::uint32_t x = static_cast<std::uint32_t>(((c.x % period) + period) % period);
            const std::uint32_t y = static_cast<std::uint32_t>(((c.y % period) + period) % period);
            std::uint32_t h = x * 374761393u + y * 668265263u + salt * 2246822519u;
            h = (h ^ (h >> 13)) * 1274126177u;
            h ^= h >> 16;
            return static_cast<float>(h) / 4294967295.0f;
        }

        float smootherstep(const float t) noexcept {
            return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
        }

        // Value noise in [0,1], seamless over `period` cells on each axis.
        float valueNoise(const vec2 p, const int period, const std::uint32_t salt) {
            const vec2 cell = glm::floor(p);
            const vec2 f = p - cell;
            const auto c = glm::ivec2(cell);
            const float a = hash(c, period, salt);
            const float b = hash(c + glm::ivec2(1, 0), period, salt);
            const float d = hash(c + glm::ivec2(0, 1), period, salt);
            const float e = hash(c + glm::ivec2(1, 1), period, salt);
            const float u = smootherstep(f.x);
            const float v = smootherstep(f.y);
            return glm::mix(glm::mix(a, b, u), glm::mix(d, e, u), v);
        }

        // Fractal value noise; each octave doubles the period so the sum still
        // tiles over the base period.
        float fbm(vec2 p, int period, const int octaves, const float gain, const std::uint32_t salt) {
            float sum = 0.0f;
            float amplitude = 0.5f;
            float norm = 0.0f;
            for (int o = 0; o < octaves; ++o) {
                sum += amplitude * valueNoise(p, period, salt + static_cast<std::uint32_t>(o) * 101u);
                norm += amplitude;
                p *= 2.0f;
                period *= 2;
                amplitude *= gain;
            }
            return sum / std::max(norm, 1.0e-6f);
        }

        // Ridged fractal noise: sharp creases, for rock strata and veining.
        float ridged(vec2 p, int period, const int octaves, const std::uint32_t salt) {
            float sum = 0.0f;
            float amplitude = 0.5f;
            float norm = 0.0f;
            for (int o = 0; o < octaves; ++o) {
                const float n = 1.0f - std::fabs(valueNoise(p, period, salt + static_cast<std::uint32_t>(o) * 71u) * 2.0f - 1.0f);
                sum += amplitude * n * n;
                norm += amplitude;
                p *= 2.0f;
                period *= 2;
                amplitude *= 0.5f;
            }
            return sum / std::max(norm, 1.0e-6f);
        }

        // Worley / cellular F1 distance in [0,1], seamless over `period`. The
        // feature points sit one per cell, jittered by the hash.
        struct Cellular {
            float f1; // nearest feature distance, normalised
            float f2; // second nearest, for edge/crack masks
            float id; // a per-cell random value of the nearest feature
        };

        Cellular cellular(const vec2 p, const int period, const std::uint32_t salt) {
            const vec2 cell = glm::floor(p);
            const vec2 f = p - cell;
            float f1 = 8.0f;
            float f2 = 8.0f;
            float id = 0.0f;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto neighbour = glm::ivec2(cell) + glm::ivec2(dx, dy);
                    const vec2 jitter{hash(neighbour, period, salt),
                                      hash(neighbour, period, salt + 977u)};
                    const vec2 point = vec2(dx, dy) + jitter - f;
                    const float dist = glm::dot(point, point);
                    if (dist < f1) {
                        f2 = f1;
                        f1 = dist;
                        id = hash(neighbour, period, salt + 1511u);
                    } else if (dist < f2) {
                        f2 = dist;
                    }
                }
            }
            return {std::sqrt(f1), std::sqrt(f2), id};
        }

        // ---- per-material surface sample -----------------------------------
        // One texel's worth of surface: a perceptual (sRGB) albedo, a height in
        // [0,1] that the normal map is differentiated from, roughness, ambient
        // occlusion, and metalness. buildMaterialBundle bakes albedo/roughness/
        // ao/metal straight into bytes and derives the normal from the height
        // field of the whole tile afterwards.
        struct Surface {
            vec3 albedo{0.5f};
            float height{0.5f};
            float roughness{0.6f};
            float occlusion{1.0f};
            float metallic{0.0f};
            // The glow colour in [0,1]; only the neon materials set it. The
            // HDR punch comes from emissiveBoost, applied as emissiveFactor.
            vec3 emissive{0.0f};
        };

        // Non-zero for the self-lit materials: the factor the emissive map is
        // multiplied by, pushed past 1 so the sign reads as bloom.
        vec3 emissiveBoost(const SurfaceMaterial material) noexcept {
            switch (material) {
                case SurfaceMaterial::NeonCyan: return vec3{0.15f, 1.6f, 1.9f};
                case SurfaceMaterial::NeonMagenta: return vec3{1.9f, 0.2f, 1.1f};
                case SurfaceMaterial::NeonWarm: return vec3{1.9f, 0.95f, 0.35f};
                default: return vec3{0.0f};
            }
        }

        // How hard each material's height field pushes the normal map. A flat
        // plastic barely perturbs the light; brick mortar and rock bite hard.
        float bumpStrength(const SurfaceMaterial material) noexcept {
            switch (material) {
                case SurfaceMaterial::Plastic: return 0.15f;
                case SurfaceMaterial::SmoothPlastic: return 0.08f;
                case SurfaceMaterial::Wood: return 1.1f;
                case SurfaceMaterial::Concrete: return 0.8f;
                case SurfaceMaterial::Asphalt: return 1.0f;
                case SurfaceMaterial::Metal: return 0.3f;
                case SurfaceMaterial::CorrodedMetal: return 0.9f;
                case SurfaceMaterial::Brick: return 2.2f;
                case SurfaceMaterial::Cobblestone: return 2.6f;
                case SurfaceMaterial::Sand: return 0.5f;
                case SurfaceMaterial::Rock: return 1.8f;
                case SurfaceMaterial::Slate: return 1.0f;
                case SurfaceMaterial::Marble: return 0.25f;
                case SurfaceMaterial::Grass: return 0.6f;
                case SurfaceMaterial::Fabric: return 0.6f;
                case SurfaceMaterial::Leather: return 0.9f;
                case SurfaceMaterial::Glass: return 0.04f;
                case SurfaceMaterial::Ice: return 0.4f;
                case SurfaceMaterial::Skin: return 0.45f;
                case SurfaceMaterial::WetConcrete: return 0.5f;
                case SurfaceMaterial::WetAsphalt: return 0.55f;
                case SurfaceMaterial::Puddle: return 0.12f;
                case SurfaceMaterial::NeonCyan:
                case SurfaceMaterial::NeonMagenta:
                case SurfaceMaterial::NeonWarm: return 0.15f;
                case SurfaceMaterial::kCount: break;
            }
            return 0.5f;
        }

        vec3 srgbMix(const vec3 a, const vec3 b, const float t) { return glm::mix(a, b, glm::clamp(t, 0.0f, 1.0f)); }

        Surface sampleSurface(const SurfaceMaterial material, const vec2 uv) {
            Surface s;
            switch (material) {
                case SurfaceMaterial::Plastic: {
                    const float n = fbm(uv * 6.0f, 6, 3, 0.5f, 11u);
                    s.albedo = vec3(0.85f) - n * 0.03f;
                    s.height = 0.5f + (n - 0.5f) * 0.4f;
                    s.roughness = 0.42f + n * 0.06f;
                    break;
                }
                case SurfaceMaterial::SmoothPlastic: {
                    s.albedo = vec3(0.88f);
                    s.height = 0.5f;
                    s.roughness = 0.17f;
                    break;
                }
                case SurfaceMaterial::Wood: {
                    // Concentric rings with a drifting centre, then fine grain
                    // streaked along the plank (v). Latewood bands are darker,
                    // slightly recessed and rougher than the earlywood.
                    const vec2 warp{fbm(uv * 3.0f, 3, 3, 0.5f, 5u), fbm(uv * 3.0f + 4.0f, 3, 3, 0.5f, 6u)};
                    const float rings = std::sin((uv.x + (warp.x - 0.5f) * 0.3f) * kPi * 2.0f * 7.0f) * 0.5f + 0.5f;
                    const float grain = fbm(vec2(uv.x * 4.0f, uv.y * 48.0f), 4, 4, 0.55f, 7u);
                    const float late = smootherstep(glm::clamp(rings * 0.7f + grain * 0.5f, 0.0f, 1.0f));
                    const vec3 early{0.52f, 0.34f, 0.18f};
                    const vec3 dark{0.30f, 0.18f, 0.09f};
                    s.albedo = srgbMix(early, dark, late) * (0.9f + grain * 0.2f);
                    s.height = 0.55f - late * 0.35f + grain * 0.15f;
                    s.roughness = 0.5f + late * 0.18f;
                    break;
                }
                case SurfaceMaterial::Concrete: {
                    const float mottle = fbm(uv * 5.0f, 5, 5, 0.55f, 13u);
                    const Cellular pits = cellular(uv * 14.0f, 14, 21u);
                    const float pit = smootherstep(glm::clamp(0.12f - pits.f1, 0.0f, 0.12f) / 0.12f);
                    const vec3 base{0.56f, 0.55f, 0.53f};
                    s.albedo = base * (0.82f + mottle * 0.3f) - pit * 0.12f;
                    s.height = 0.6f + (mottle - 0.5f) * 0.4f - pit * 0.5f;
                    s.roughness = 0.88f + mottle * 0.08f;
                    s.occlusion = 1.0f - pit * 0.5f;
                    break;
                }
                case SurfaceMaterial::Asphalt: {
                    // Dark binder with lighter stone aggregate pressed in; the
                    // stones sit proud and are a touch glossier than the tar.
                    const Cellular agg = cellular(uv * 22.0f, 22, 31u);
                    const float stone = smootherstep(glm::clamp(0.42f - agg.f1, 0.0f, 0.42f) / 0.42f);
                    const float grit = fbm(uv * 40.0f, 40, 3, 0.5f, 33u);
                    const vec3 tar{0.09f, 0.09f, 0.10f};
                    const vec3 rock{0.34f + agg.id * 0.12f, 0.33f, 0.31f};
                    s.albedo = srgbMix(tar, rock, stone) * (0.85f + grit * 0.25f);
                    s.height = 0.4f + stone * 0.4f + grit * 0.15f;
                    s.roughness = 0.97f - stone * 0.22f;
                    s.occlusion = 0.8f + stone * 0.2f;
                    break;
                }
                case SurfaceMaterial::Metal: {
                    // Brushed: fine streaks along u perturb both the normal and
                    // the roughness so highlights smear the way they do on a
                    // milled surface.
                    const float brush = fbm(vec2(uv.x * 160.0f, uv.y * 3.0f), 3, 3, 0.5f, 41u);
                    s.albedo = vec3(0.62f, 0.63f, 0.65f) * (0.92f + brush * 0.16f);
                    s.height = 0.5f + (brush - 0.5f) * 0.6f;
                    s.roughness = 0.28f + brush * 0.12f;
                    s.metallic = 1.0f;
                    break;
                }
                case SurfaceMaterial::CorrodedMetal: {
                    // Bare metal where it is clean; rust eats the metalness and
                    // paints it orange-brown and rough where the patches spread.
                    const float rust = smootherstep(glm::clamp(fbm(uv * 6.0f, 6, 5, 0.55f, 43u) * 1.4f - 0.35f, 0.0f, 1.0f));
                    const float grain = fbm(uv * 48.0f, 48, 3, 0.5f, 44u);
                    const vec3 steel{0.6f, 0.61f, 0.63f};
                    const vec3 oxide{0.33f, 0.16f, 0.08f};
                    s.albedo = srgbMix(steel, oxide, rust) * (0.9f + grain * 0.2f);
                    s.height = 0.55f - rust * 0.3f + grain * 0.2f;
                    s.roughness = glm::mix(0.32f, 0.92f, rust);
                    s.metallic = 1.0f - rust * 0.85f;
                    s.occlusion = 1.0f - rust * 0.25f;
                    break;
                }
                case SurfaceMaterial::Brick: {
                    // A running-bond lattice: every other course is offset half
                    // a brick. Mortar lines sit in deep recesses between.
                    constexpr float courses = 6.0f;
                    constexpr float perCourse = 3.0f;
                    const float row = std::floor(uv.y * courses);
                    const float offset = (static_cast<int>(row) & 1) ? 0.5f : 0.0f;
                    const float bx = uv.x * perCourse + offset;
                    const float by = uv.y * courses;
                    const vec2 inBrick{bx - std::floor(bx), by - std::floor(by)};
                    constexpr float mortar = 0.08f;
                    const float edge = std::min({inBrick.x, 1.0f - inBrick.x, inBrick.y, 1.0f - inBrick.y});
                    const float joint = smootherstep(glm::clamp(edge / mortar, 0.0f, 1.0f));
                    const float tint = hash(glm::ivec2(std::floor(bx), row), 256, 51u);
                    const float grain = fbm(uv * 30.0f, 30, 3, 0.5f, 52u);
                    const vec3 brickCol = vec3(0.52f + tint * 0.18f, 0.22f + tint * 0.08f, 0.16f) * (0.85f + grain * 0.3f);
                    const vec3 mortarCol{0.56f, 0.54f, 0.5f};
                    s.albedo = srgbMix(mortarCol, brickCol, joint);
                    s.height = glm::mix(0.2f, 0.85f, joint) + grain * 0.05f;
                    s.roughness = glm::mix(0.9f, 0.82f, joint);
                    s.occlusion = glm::mix(0.55f, 1.0f, joint);
                    break;
                }
                case SurfaceMaterial::Cobblestone: {
                    // Rounded stones from cellular cells, mortar sunk between.
                    const Cellular c = cellular(uv * 9.0f, 9, 61u);
                    const float joint = smootherstep(glm::clamp((c.f2 - c.f1) / 0.14f, 0.0f, 1.0f));
                    const float dome = smootherstep(glm::clamp(1.0f - c.f1 * 1.6f, 0.0f, 1.0f));
                    const float grain = fbm(uv * 36.0f, 36, 3, 0.5f, 62u);
                    const vec3 stone = vec3(0.4f + c.id * 0.22f, 0.4f + c.id * 0.18f, 0.38f + c.id * 0.16f) * (0.85f + grain * 0.3f);
                    const vec3 mortarCol{0.33f, 0.32f, 0.3f};
                    s.albedo = srgbMix(mortarCol, stone, joint);
                    s.height = glm::mix(0.15f, 0.9f, joint) * (0.7f + dome * 0.3f);
                    s.roughness = 0.8f + grain * 0.12f;
                    s.occlusion = glm::mix(0.5f, 1.0f, joint);
                    break;
                }
                case SurfaceMaterial::Sand: {
                    const float dunes = fbm(vec2(uv.x * 8.0f, uv.y * 10.0f), 8, 4, 0.55f, 71u);
                    const float grit = fbm(uv * 90.0f, 90, 2, 0.5f, 72u);
                    s.albedo = vec3(0.76f, 0.67f, 0.48f) * (0.9f + dunes * 0.2f) + grit * 0.04f;
                    s.height = 0.5f + (dunes - 0.5f) * 0.6f + (grit - 0.5f) * 0.1f;
                    s.roughness = 0.9f + grit * 0.08f;
                    break;
                }
                case SurfaceMaterial::Rock: {
                    const float strata = ridged(vec2(uv.x * 4.0f, uv.y * 9.0f), 4, 5, 81u);
                    const float detail = fbm(uv * 20.0f, 20, 4, 0.55f, 82u);
                    const float tone = strata * 0.6f + detail * 0.4f;
                    s.albedo = srgbMix(vec3(0.33f, 0.31f, 0.29f), vec3(0.52f, 0.5f, 0.47f), tone);
                    s.height = tone;
                    s.roughness = 0.78f + detail * 0.12f;
                    s.occlusion = 0.7f + strata * 0.3f;
                    break;
                }
                case SurfaceMaterial::Slate: {
                    const float layers = ridged(vec2(uv.x * 3.0f, uv.y * 16.0f), 3, 4, 91u);
                    const float detail = fbm(uv * 24.0f, 24, 3, 0.5f, 92u);
                    s.albedo = srgbMix(vec3(0.19f, 0.21f, 0.24f), vec3(0.34f, 0.37f, 0.41f), layers * 0.7f + detail * 0.3f);
                    s.height = layers * 0.7f + detail * 0.3f;
                    s.roughness = 0.46f + detail * 0.12f;
                    break;
                }
                case SurfaceMaterial::Marble: {
                    // Turbulent veins threading a near-white stone.
                    const float turb = fbm(uv * 4.0f, 4, 5, 0.6f, 101u);
                    const float vein = std::sin((uv.x + uv.y + turb * 2.5f) * kPi * 3.0f) * 0.5f + 0.5f;
                    const float ink = smootherstep(glm::clamp((0.5f - std::fabs(vein - 0.5f) * 2.0f) * 1.4f - 0.3f, 0.0f, 1.0f));
                    s.albedo = srgbMix(vec3(0.9f, 0.9f, 0.88f), vec3(0.4f, 0.42f, 0.46f), ink * 0.8f);
                    s.height = 0.5f - ink * 0.1f;
                    s.roughness = 0.18f + ink * 0.1f;
                    break;
                }
                case SurfaceMaterial::Grass: {
                    const float patch = fbm(uv * 7.0f, 7, 4, 0.55f, 111u);
                    const float blades = fbm(vec2(uv.x * 60.0f, uv.y * 18.0f), 18, 3, 0.5f, 112u);
                    s.albedo = srgbMix(vec3(0.22f, 0.33f, 0.12f), vec3(0.36f, 0.46f, 0.18f), patch) * (0.85f + blades * 0.3f);
                    s.height = 0.5f + (blades - 0.5f) * 0.7f;
                    s.roughness = 0.9f;
                    s.occlusion = 0.8f + patch * 0.2f;
                    break;
                }
                case SurfaceMaterial::Fabric: {
                    // Over-under weave: warp and weft threads alternate, each a
                    // rounded ridge, so the normal map reads as cloth.
                    const float warp = std::sin(uv.x * kPi * 2.0f * 40.0f) * 0.5f + 0.5f;
                    const float weft = std::sin(uv.y * kPi * 2.0f * 40.0f) * 0.5f + 0.5f;
                    const float over = std::fmod(std::floor(uv.x * 40.0f) + std::floor(uv.y * 40.0f), 2.0f) < 1.0f ? warp : weft;
                    const float fuzz = fbm(uv * 120.0f, 120, 2, 0.5f, 121u);
                    s.albedo = vec3(0.5f, 0.48f, 0.44f) * (0.85f + over * 0.2f + fuzz * 0.1f);
                    s.height = 0.4f + over * 0.5f;
                    s.roughness = 0.88f + fuzz * 0.08f;
                    s.occlusion = 0.75f + over * 0.25f;
                    break;
                }
                case SurfaceMaterial::Leather: {
                    // Pebbled grain: cellular domes with cracked valleys.
                    const Cellular c = cellular(uv * 30.0f, 30, 131u);
                    const float dome = smootherstep(glm::clamp(1.0f - c.f1 * 1.4f, 0.0f, 1.0f));
                    const float crack = smootherstep(glm::clamp((c.f2 - c.f1) / 0.1f, 0.0f, 1.0f));
                    const float grain = fbm(uv * 80.0f, 80, 2, 0.5f, 132u);
                    s.albedo = vec3(0.34f, 0.2f, 0.12f) * (0.8f + dome * 0.25f + grain * 0.15f);
                    s.height = 0.3f + dome * 0.5f * crack;
                    s.roughness = 0.55f + (1.0f - dome) * 0.2f;
                    s.occlusion = glm::mix(0.6f, 1.0f, crack);
                    break;
                }
                case SurfaceMaterial::Glass: {
                    const float n = fbm(uv * 4.0f, 4, 2, 0.5f, 141u);
                    s.albedo = vec3(0.92f, 0.95f, 0.96f);
                    s.height = 0.5f + (n - 0.5f) * 0.2f;
                    s.roughness = 0.04f;
                    break;
                }
                case SurfaceMaterial::Ice: {
                    const Cellular c = cellular(uv * 7.0f, 7, 151u);
                    const float crack = smootherstep(glm::clamp(0.03f / std::max(c.f2 - c.f1, 1.0e-3f) - 0.6f, 0.0f, 1.0f));
                    const float cloud = fbm(uv * 5.0f, 5, 4, 0.6f, 152u);
                    s.albedo = srgbMix(vec3(0.78f, 0.88f, 0.95f), vec3(0.95f, 0.98f, 1.0f), cloud) - crack * 0.1f;
                    s.height = 0.5f + (cloud - 0.5f) * 0.3f - crack * 0.4f;
                    s.roughness = glm::mix(0.1f, 0.4f, crack);
                    break;
                }
                case SurfaceMaterial::Skin: {
                    // Fleshy base with fine pores (cellular) and a slow mottle
                    // of blood tone under it. Pores are the normal-map detail
                    // that makes grazing light read as skin; the T-zone reads a
                    // touch oilier (lower roughness).
                    const Cellular pores = cellular(uv * 90.0f, 90, 161u);
                    const float pore = smootherstep(glm::clamp(1.0f - pores.f1 * 1.8f, 0.0f, 1.0f));
                    const float mottle = fbm(uv * 8.0f, 8, 4, 0.55f, 162u);
                    const float oil = fbm(uv * 3.0f, 3, 3, 0.5f, 163u);
                    const vec3 flesh{0.79f, 0.57f, 0.49f};
                    const vec3 blush{0.72f, 0.42f, 0.4f};
                    s.albedo = srgbMix(flesh, blush, mottle * 0.5f) * (0.96f + pore * 0.06f);
                    s.height = 0.5f - pore * 0.4f + (mottle - 0.5f) * 0.2f;
                    s.roughness = glm::mix(0.52f, 0.34f, oil) + pore * 0.08f;
                    s.occlusion = 1.0f - pore * 0.15f;
                    break;
                }
                case SurfaceMaterial::WetConcrete: {
                    // Concrete gone dark under a film of water: the albedo
                    // drops, the surface smooths, and shallow hollows pool into
                    // near-mirror wet patches that throw the lamps back.
                    const float mottle = fbm(uv * 5.0f, 5, 5, 0.55f, 211u);
                    const float hollow = fbm(uv * 3.0f, 3, 4, 0.6f, 212u);
                    const float wet = smootherstep(glm::clamp((hollow - 0.35f) * 2.2f, 0.0f, 1.0f));
                    const vec3 dry{0.22f, 0.22f, 0.21f};
                    s.albedo = dry * (0.75f + mottle * 0.3f) * glm::mix(1.0f, 0.45f, wet);
                    s.height = 0.5f + (mottle - 0.5f) * 0.3f - wet * 0.2f;
                    s.roughness = glm::mix(0.5f, 0.08f, wet);
                    s.occlusion = 0.85f + mottle * 0.15f;
                    break;
                }
                case SurfaceMaterial::WetAsphalt: {
                    // Rain-soaked road: dark binder, the aggregate barely
                    // showing, a low sheen everywhere and slick ribbons where
                    // the water sits in the wheel ruts.
                    const Cellular agg = cellular(uv * 22.0f, 22, 221u);
                    const float stone = smootherstep(glm::clamp(0.4f - agg.f1, 0.0f, 0.4f) / 0.4f);
                    const float ruts = std::sin(uv.x * kPi * 2.0f) * 0.5f + 0.5f;
                    const float wet = smootherstep(glm::clamp(0.4f + ruts * 0.5f + fbm(uv * 4.0f, 4, 3, 0.5f, 222u) * 0.4f - 0.3f, 0.0f, 1.0f));
                    const vec3 tar{0.045f, 0.046f, 0.05f};
                    s.albedo = tar + stone * 0.04f;
                    s.height = 0.45f + stone * 0.2f;
                    s.roughness = glm::mix(0.35f, 0.07f, wet) + stone * 0.1f;
                    s.occlusion = 0.9f;
                    break;
                }
                case SurfaceMaterial::Puddle: {
                    // Standing water: a dark, almost-mirror skin with slow
                    // ripple normals so a reflected lamp wobbles a little.
                    const float r1 = std::sin((uv.x * 9.0f + uv.y * 3.0f) * kPi * 2.0f);
                    const float r2 = std::sin((uv.x * 4.0f - uv.y * 11.0f) * kPi * 2.0f + 1.3f);
                    const float ripple = (r1 + r2) * 0.5f;
                    s.albedo = vec3(0.03f, 0.035f, 0.045f);
                    s.height = 0.5f + ripple * 0.5f;
                    s.roughness = 0.035f + (ripple * 0.5f + 0.5f) * 0.03f;
                    s.occlusion = 1.0f;
                    break;
                }
                case SurfaceMaterial::NeonCyan:
                case SurfaceMaterial::NeonMagenta:
                case SurfaceMaterial::NeonWarm: {
                    // A glass tube: a hot bright core fading to the rim, with a
                    // faint lengthwise flicker. The colour is carried by the
                    // emissive boost; the map itself is a 0..1 pattern.
                    const vec3 hue = material == SurfaceMaterial::NeonCyan ? vec3{0.3f, 1.0f, 1.0f}
                                   : material == SurfaceMaterial::NeonMagenta ? vec3{1.0f, 0.25f, 0.8f}
                                   : vec3{1.0f, 0.7f, 0.3f};
                    const float tube = 1.0f - std::fabs(uv.y - 0.5f) * 2.0f;
                    const float core = smootherstep(glm::clamp(tube * 1.4f - 0.2f, 0.0f, 1.0f));
                    const float flicker = 0.85f + fbm(vec2(uv.x * 8.0f, 0.5f), 8, 2, 0.5f, 231u) * 0.3f;
                    s.albedo = hue * 0.35f;
                    s.emissive = hue * core * flicker;
                    s.height = 0.5f + core * 0.3f;
                    s.roughness = 0.25f;
                    s.occlusion = 1.0f;
                    break;
                }
                case SurfaceMaterial::kCount:
                    break;
            }
            s.albedo = glm::clamp(s.albedo, vec3(0.0f), vec3(1.0f));
            s.height = glm::clamp(s.height, 0.0f, 1.0f);
            s.roughness = glm::clamp(s.roughness, 0.03f, 1.0f);
            s.occlusion = glm::clamp(s.occlusion, 0.0f, 1.0f);
            s.metallic = glm::clamp(s.metallic, 0.0f, 1.0f);
            s.emissive = glm::clamp(s.emissive, vec3(0.0f), vec3(1.0f));
            return s;
        }

        std::uint8_t toByte(const float value) noexcept {
            return static_cast<std::uint8_t>(std::lround(glm::clamp(value, 0.0f, 1.0f) * 255.0f));
        }

        types::ImageData makeImage(std::string name, const std::uint32_t resolution) {
            types::ImageData image;
            image.name = std::move(name);
            image.mimeType = "image/raw";
            image.width = resolution;
            image.height = resolution;
            image.rgbaPixels.resize(static_cast<std::size_t>(resolution) * resolution * 4u, 0u);
            return image;
        }
    }

    types::VisualAssetBundle buildMaterialBundle(const std::uint32_t resolution) {
        const std::uint32_t res = std::max<std::uint32_t>(resolution, 8u);
        types::VisualAssetBundle bundle;
        bundle.name = "YorkEngine built-in materials";

        // One repeating, trilinear sampler for every generated map.
        bundle.samplers.push_back(types::SamplerData{});

        const auto count = static_cast<std::size_t>(SurfaceMaterial::kCount);
        bundle.images.reserve(count * 3);
        bundle.textures.reserve(count * 3);
        bundle.materials.reserve(count);

        std::vector<float> heights(static_cast<std::size_t>(res) * res);

        for (std::size_t m = 0; m < count; ++m) {
            const auto material = static_cast<SurfaceMaterial>(m);
            const std::string base{MaterialLibrary::name(material)};
            const vec3 boost = emissiveBoost(material);
            const bool emits = glm::dot(boost, boost) > 0.0f;

            types::ImageData albedo = makeImage(base + "_albedo", res);
            types::ImageData orm = makeImage(base + "_orm", res);
            types::ImageData normal = makeImage(base + "_normal", res);
            types::ImageData emissive = emits ? makeImage(base + "_emissive", res) : types::ImageData{};

            // First pass: albedo + packed occlusion/roughness/metal (and any
            // glow), and stash the height field for the normal pass.
            for (std::uint32_t y = 0; y < res; ++y) {
                for (std::uint32_t x = 0; x < res; ++x) {
                    const vec2 uv{(static_cast<float>(x) + 0.5f) / static_cast<float>(res),
                                  (static_cast<float>(y) + 0.5f) / static_cast<float>(res)};
                    const Surface s = sampleSurface(material, uv);
                    const std::size_t px = (static_cast<std::size_t>(y) * res + x) * 4u;
                    albedo.rgbaPixels[px + 0] = toByte(s.albedo.r);
                    albedo.rgbaPixels[px + 1] = toByte(s.albedo.g);
                    albedo.rgbaPixels[px + 2] = toByte(s.albedo.b);
                    albedo.rgbaPixels[px + 3] = 255u;
                    // glTF packing the PBR shader reads: occlusion from .r,
                    // roughness from .g, metalness from .b.
                    orm.rgbaPixels[px + 0] = toByte(s.occlusion);
                    orm.rgbaPixels[px + 1] = toByte(s.roughness);
                    orm.rgbaPixels[px + 2] = toByte(s.metallic);
                    orm.rgbaPixels[px + 3] = 255u;
                    if (emits) {
                        emissive.rgbaPixels[px + 0] = toByte(s.emissive.r);
                        emissive.rgbaPixels[px + 1] = toByte(s.emissive.g);
                        emissive.rgbaPixels[px + 2] = toByte(s.emissive.b);
                        emissive.rgbaPixels[px + 3] = 255u;
                    }
                    heights[static_cast<std::size_t>(y) * res + x] = s.height;
                }
            }

            // Second pass: tangent-space normal (glTF +Y) from the height
            // field, differenced with wraparound so it stays seamless.
            const float strength = bumpStrength(material) * static_cast<float>(res) / 256.0f;
            for (std::uint32_t y = 0; y < res; ++y) {
                for (std::uint32_t x = 0; x < res; ++x) {
                    const std::uint32_t xl = (x + res - 1) % res;
                    const std::uint32_t xr = (x + 1) % res;
                    const std::uint32_t yt = (y + res - 1) % res;
                    const std::uint32_t yb = (y + 1) % res;
                    const float hl = heights[static_cast<std::size_t>(y) * res + xl];
                    const float hr = heights[static_cast<std::size_t>(y) * res + xr];
                    const float ht = heights[static_cast<std::size_t>(yt) * res + x];
                    const float hb = heights[static_cast<std::size_t>(yb) * res + x];
                    // +X right, +Y up (texture v runs down, so top-minus-bottom
                    // gives the OpenGL green channel), +Z out of the surface.
                    vec3 n{(hl - hr) * strength, (ht - hb) * strength, 1.0f};
                    n = glm::normalize(n);
                    const std::size_t px = (static_cast<std::size_t>(y) * res + x) * 4u;
                    normal.rgbaPixels[px + 0] = toByte(n.x * 0.5f + 0.5f);
                    normal.rgbaPixels[px + 1] = toByte(n.y * 0.5f + 0.5f);
                    normal.rgbaPixels[px + 2] = toByte(n.z * 0.5f + 0.5f);
                    normal.rgbaPixels[px + 3] = 255u;
                }
            }

            const auto albedoTex = static_cast<std::uint32_t>(bundle.images.size());
            bundle.images.push_back(std::move(albedo));
            bundle.textures.push_back(types::TextureData{.imageIndex = albedoTex, .samplerIndex = 0u});
            const auto ormTex = static_cast<std::uint32_t>(bundle.images.size());
            bundle.images.push_back(std::move(orm));
            bundle.textures.push_back(types::TextureData{.imageIndex = ormTex, .samplerIndex = 0u});
            const auto normalTex = static_cast<std::uint32_t>(bundle.images.size());
            bundle.images.push_back(std::move(normal));
            bundle.textures.push_back(types::TextureData{.imageIndex = normalTex, .samplerIndex = 0u});

            types::SceneMaterialData data;
            data.name = base;
            data.baseColorFactor = glm::vec4(1.0f); // the part's Color tints this
            data.baseColorTextureIndex = albedoTex;
            data.metallicFactor = 1.0f;
            data.roughnessFactor = 1.0f;
            data.metallicRoughnessTextureIndex = ormTex;
            data.occlusionTextureIndex = ormTex; // same packed image, .r is AO
            data.occlusionStrength = 1.0f;
            data.normalMapTextureIndex = normalTex;
            data.normalScale = 1.0f;
            if (emits) {
                const auto emissiveTex = static_cast<std::uint32_t>(bundle.images.size());
                bundle.images.push_back(std::move(emissive));
                bundle.textures.push_back(types::TextureData{.imageIndex = emissiveTex, .samplerIndex = 0u});
                data.emissiveTextureIndex = emissiveTex;
                data.emissiveFactor = boost; // HDR: pushes the glow into bloom
            }
            bundle.materials.push_back(std::move(data));
        }

        return bundle;
    }

    void MaterialLibrary::bind(const std::vector<render::MaterialId> &ids) {
        const std::size_t n = std::min(ids.size(), ids_.size());
        for (std::size_t i = 0; i < n; ++i)
            ids_[i] = ids[i];
        bound_ = n == ids_.size();
    }

    std::optional<render::MaterialId> MaterialLibrary::id(const SurfaceMaterial material) const {
        const auto index = static_cast<std::size_t>(material);
        if (index >= ids_.size())
            return std::nullopt;
        return ids_[index];
    }

    std::optional<render::MaterialId> MaterialLibrary::id(const std::string_view name) const {
        if (pbr_ != nullptr && pbr_->has(name)) {
            if (const auto loaded = pbr_->resolve(name))
                return loaded;
        }
        if (const auto material = parse(name))
            return id(*material);
        return std::nullopt;
    }

    std::optional<std::string_view> MaterialLibrary::name(const render::MaterialId id) const {
        for (std::size_t i = 0; i < ids_.size(); ++i)
            if (ids_[i] == id)
                return name(static_cast<SurfaceMaterial>(i));
        if (pbr_ != nullptr)
            return pbr_->nameOf(id);
        return std::nullopt;
    }

    std::string_view MaterialLibrary::name(const SurfaceMaterial material) noexcept {
        switch (material) {
            case SurfaceMaterial::Plastic: return "Plastic";
            case SurfaceMaterial::SmoothPlastic: return "SmoothPlastic";
            case SurfaceMaterial::Wood: return "Wood";
            case SurfaceMaterial::Concrete: return "Concrete";
            case SurfaceMaterial::Asphalt: return "Asphalt";
            case SurfaceMaterial::Metal: return "Metal";
            case SurfaceMaterial::CorrodedMetal: return "CorrodedMetal";
            case SurfaceMaterial::Brick: return "Brick";
            case SurfaceMaterial::Cobblestone: return "Cobblestone";
            case SurfaceMaterial::Sand: return "Sand";
            case SurfaceMaterial::Rock: return "Rock";
            case SurfaceMaterial::Slate: return "Slate";
            case SurfaceMaterial::Marble: return "Marble";
            case SurfaceMaterial::Grass: return "Grass";
            case SurfaceMaterial::Fabric: return "Fabric";
            case SurfaceMaterial::Leather: return "Leather";
            case SurfaceMaterial::Glass: return "Glass";
            case SurfaceMaterial::Ice: return "Ice";
            case SurfaceMaterial::Skin: return "Skin";
            case SurfaceMaterial::WetConcrete: return "WetConcrete";
            case SurfaceMaterial::WetAsphalt: return "WetAsphalt";
            case SurfaceMaterial::Puddle: return "Puddle";
            case SurfaceMaterial::NeonCyan: return "NeonCyan";
            case SurfaceMaterial::NeonMagenta: return "NeonMagenta";
            case SurfaceMaterial::NeonWarm: return "NeonWarm";
            case SurfaceMaterial::kCount: break;
        }
        return "Plastic";
    }

    std::optional<SurfaceMaterial> MaterialLibrary::parse(const std::string_view name) noexcept {
        for (std::size_t i = 0; i < static_cast<std::size_t>(SurfaceMaterial::kCount); ++i) {
            const auto material = static_cast<SurfaceMaterial>(i);
            if (MaterialLibrary::name(material) == name)
                return material;
        }
        return std::nullopt;
    }
}
