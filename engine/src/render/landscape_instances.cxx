#include "engine/render/landscape_instances.hxx"

#include "engine/render/terrain_surface.hxx"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace york::engine {
    namespace {
        float checked(const float value, const float low, const float high, const char *what) {
            if (!std::isfinite(value) || value < low || value > high)
                throw std::invalid_argument(std::string{what} + " must be between " + std::to_string(low) +
                                            " and " + std::to_string(high));
            return value;
        }

        [[nodiscard]] uint32_t hash2(const int x, const int y, const uint32_t seed) {
            uint32_t h = static_cast<uint32_t>(x) * 0x8da6b343U ^ static_cast<uint32_t>(y) * 0xd8163841U ^ seed * 0xcb1ab31fU;
            h ^= h >> 13;
            h *= 0x5bd1e995U;
            h ^= h >> 15;
            return h;
        }

        // Gradient noise in -1..1.
        [[nodiscard]] float gradient(const float x, const float y, const uint32_t seed) {
            const int ix = static_cast<int>(std::floor(x));
            const int iy = static_cast<int>(std::floor(y));
            const float fx = x - static_cast<float>(ix);
            const float fy = y - static_cast<float>(iy);
            const auto dotGrid = [&](const int cx, const int cy) {
                const float angle = static_cast<float>(hash2(ix + cx, iy + cy, seed) & 0xffffU) / 65535.0f * 6.2831853f;
                return std::cos(angle) * (fx - static_cast<float>(cx)) + std::sin(angle) * (fy - static_cast<float>(cy));
            };
            const float ux = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
            const float uy = fy * fy * fy * (fy * (fy * 6.0f - 15.0f) + 10.0f);
            const float a = dotGrid(0, 0) + (dotGrid(1, 0) - dotGrid(0, 0)) * ux;
            const float b = dotGrid(0, 1) + (dotGrid(1, 1) - dotGrid(0, 1)) * ux;
            return (a + (b - a) * uy) * 1.41421356f;
        }

        [[nodiscard]] float fbm(float x, float y, const uint32_t seed, const int octaves) {
            float sum = 0.0f, amplitude = 0.5f;
            for (int octave = 0; octave < octaves; ++octave) {
                sum += gradient(x, y, seed + static_cast<uint32_t>(octave) * 101U) * amplitude;
                x = x * 2.03f + 17.1f;
                y = y * 2.03f - 9.7f;
                amplitude *= 0.5f;
            }
            return sum;
        }

        // Sharp crests: rolling ridges and valleys.
        [[nodiscard]] float ridged(float x, float y, const uint32_t seed, const int octaves) {
            float sum = 0.0f, amplitude = 0.5f, weight = 1.0f;
            for (int octave = 0; octave < octaves; ++octave) {
                float n = 1.0f - std::abs(gradient(x, y, seed + 7919U + static_cast<uint32_t>(octave) * 131U));
                n *= n * weight;
                weight = std::clamp(n * 1.5f, 0.0f, 1.0f);
                sum += n * amplitude;
                x = x * 2.1f + 3.3f;
                y = y * 2.1f + 5.9f;
                amplitude *= 0.5f;
            }
            return sum;
        }
    }

    TerrainInstance::TerrainInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)}, layers_{TerrainSurface::defaultLayers()} {}
    void TerrainInstance::changed() { ++version_; }

    void TerrainInstance::setRuggedness(const float amount) {
        ruggedness_ = checked(amount, 0.0f, 1.0f, "Ruggedness");
        changed();
    }

    const std::string &TerrainInstance::layerMaterial(const std::uint32_t role) const {
        if (role >= layers_.size())
            throw std::out_of_range("Terrain layer role");
        return layers_[role];
    }

    void TerrainInstance::setLayerMaterial(const std::uint32_t role, std::string name) {
        if (role >= layers_.size())
            throw std::out_of_range("Terrain layer role");
        // Empty restores the role's default.
        if (name.empty())
            name = TerrainSurface::defaultLayers()[role];
        if (layers_[role] == name)
            return;
        layers_[role] = std::move(name);
        ++surfaceVersion_;
    }

    void TerrainInstance::setRockAngle(const float degrees) {
        rockAngle_ = checked(degrees, 5.0f, 85.0f, "RockAngle");
        ++surfaceVersion_;
    }

    void TerrainInstance::setCliffAngle(const float degrees) {
        cliffAngle_ = checked(degrees, 5.0f, 89.0f, "CliffAngle");
        ++surfaceVersion_;
    }

    void TerrainInstance::setPeakLine(const float fraction) {
        peakLine_ = checked(fraction, 0.0f, 1.0f, "PeakLine");
        ++surfaceVersion_;
    }
    void TerrainInstance::setSize(const float metres) { size_ = checked(metres, 16.0f, 65536.0f, "Size"); changed(); }
    void TerrainInstance::setResolution(const int samples) {
        if (samples < 65 || samples > 2049)
            throw std::invalid_argument("Resolution must be between 65 and 2049");
        if (samples != resolution_ && !sculptEdits_.empty())
            throw std::invalid_argument("Clear sculpt edits before changing Resolution");
        if (samples != resolution_ && !wear_.empty())
            throw std::invalid_argument("Clear the wear paint before changing Resolution");
        resolution_ = samples;
        changed();
    }
    void TerrainInstance::setHeight(const float metres) { height_ = checked(metres, 0.0f, 10000.0f, "Height"); changed(); }
    void TerrainInstance::setHillScale(const float metres) { hillScale_ = checked(metres, 1.0f, 100000.0f, "HillScale"); changed(); }
    void TerrainInstance::setSeed(const int seed) { seed_ = seed; changed(); }
    void TerrainInstance::setFlatRadius(const float metres) { flatRadius_ = checked(metres, 0.0f, 100000.0f, "FlatRadius"); changed(); }

    void TerrainInstance::setSculptEdits(SculptEdits edits) {
        const auto count = static_cast<std::uint32_t>(resolution_) * static_cast<std::uint32_t>(resolution_);
        for (const auto &[index, offset] : edits)
            if (index >= count || !std::isfinite(offset) || std::abs(offset) > 100000.0f)
                throw std::invalid_argument("Invalid terrain sculpt edit");
        sculptEdits_ = std::move(edits);
        changed();
    }

    void TerrainInstance::clearSculpt() {
        if (!sculptEdits_.empty()) { sculptEdits_.clear(); changed(); }
    }

    void TerrainInstance::setWearPaint(WearPaint wear) {
        const auto count = static_cast<std::uint32_t>(resolution_) * static_cast<std::uint32_t>(resolution_);
        for (const auto &[index, amount] : wear)
            if (index >= count || !std::isfinite(amount) || amount < 0.0f || amount > 1.0f)
                throw std::invalid_argument("Invalid terrain wear paint");
        wear_ = std::move(wear);
        wearDense_.clear();
        if (!wear_.empty()) {
            wearDense_.assign(count, 0.0f);
            for (const auto &[index, amount] : wear_)
                wearDense_[index] = amount;
        }
        // The look is baked into the chunk meshes and the grass tiles, both
        // rebuilt on a version change.
        changed();
    }

    float TerrainInstance::wearAt(float x, float z) const {
        if (wearDense_.empty() || !std::isfinite(x) || !std::isfinite(z))
            return 0.0f;
        const int n = resolution_;
        const float spacing = size_ / static_cast<float>(n - 1);
        const float gx = std::clamp((x + 0.5f * size_) / spacing, 0.0f, static_cast<float>(n - 1));
        const float gz = std::clamp((z + 0.5f * size_) / spacing, 0.0f, static_cast<float>(n - 1));
        const int x0 = std::min(static_cast<int>(gx), n - 2);
        const int z0 = std::min(static_cast<int>(gz), n - 2);
        const float fx = gx - static_cast<float>(x0);
        const float fz = gz - static_cast<float>(z0);
        const auto at = [&](const int ix, const int iz) { return wearDense_[static_cast<std::size_t>(iz) * n + ix]; };
        const float a = at(x0, z0) + (at(x0 + 1, z0) - at(x0, z0)) * fx;
        const float b = at(x0, z0 + 1) + (at(x0 + 1, z0 + 1) - at(x0, z0 + 1)) * fx;
        return a + (b - a) * fz;
    }

    bool TerrainInstance::sculpt(const glm::vec2 center, const float radius, const float amount) {
        if (!std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(radius) ||
            !std::isfinite(amount) || radius <= 0.0f || radius > size_ || std::abs(amount) > 1000.0f)
            throw std::invalid_argument("Invalid terrain brush");
        if (amount == 0.0f || center.x + radius < -size_ * 0.5f || center.x - radius > size_ * 0.5f ||
            center.y + radius < -size_ * 0.5f || center.y - radius > size_ * 0.5f) return false;
        const float spacing = size_ / static_cast<float>(resolution_ - 1);
        const auto bound = [&](float coordinate) {
            return std::clamp((coordinate + size_ * 0.5f) / spacing, 0.0f, static_cast<float>(resolution_ - 1));
        };
        const int x0 = static_cast<int>(std::ceil(bound(center.x - radius)));
        const int x1 = static_cast<int>(std::floor(bound(center.x + radius)));
        const int z0 = static_cast<int>(std::ceil(bound(center.y - radius)));
        const int z1 = static_cast<int>(std::floor(bound(center.y + radius)));
        bool modified = false;
        const bool updateCached = generated_ == version_;
        for (int z = z0; z <= z1; ++z) for (int x = x0; x <= x1; ++x) {
            const glm::vec2 p{-size_ * 0.5f + x * spacing, -size_ * 0.5f + z * spacing};
            const float t = glm::length(p - center) / radius;
            if (t >= 1.0f) continue;
            const float weight = (1.0f - t) * (1.0f - t) * (1.0f + 2.0f * t);
            const auto index = static_cast<std::uint32_t>(z * resolution_ + x);
            const auto found = sculptEdits_.find(index);
            const float before = found == sculptEdits_.end() ? 0.0f : found->second;
            const float after = std::clamp(before + amount * weight, -100000.0f, 100000.0f);
            if (after != before) {
                if (after == 0.0f) sculptEdits_.erase(index);
                else sculptEdits_[index] = after;
                if (updateCached) heights_[index] += after - before;
                modified = true;
            }
        }
        if (modified) {
            changed();
            if (updateCached) generated_ = version_;
        }
        return modified;
    }

    std::optional<glm::vec3> TerrainInstance::raycast(const glm::vec3 origin, const glm::vec3 direction) const {
        if (glm::any(glm::isnan(origin)) || glm::any(glm::isinf(origin)) ||
            glm::any(glm::isnan(direction)) || glm::any(glm::isinf(direction)) || glm::length(direction) < 1.0e-6f)
            return std::nullopt;
        const glm::vec3 ray = glm::normalize(direction);
        const float half = size_ * 0.5f;
        float enter = 0.0f, exit = std::numeric_limits<float>::max();
        for (int axis : {0, 2}) {
            if (std::abs(ray[axis]) < 1.0e-8f) {
                if (origin[axis] < -half || origin[axis] > half) return std::nullopt;
            } else {
                float a = (-half - origin[axis]) / ray[axis];
                float b = (half - origin[axis]) / ray[axis];
                if (a > b) std::swap(a, b);
                enter = std::max(enter, a); exit = std::min(exit, b);
            }
        }
        if (exit < enter) return std::nullopt;
        const auto &values = heights();
        const float spacing = size_ / static_cast<float>(resolution_ - 1);
        const float maxOffset = sculptEdits_.empty() ? 0.0f : 100000.0f;
        if (std::abs(ray.y) < 1.0e-8f && exit == std::numeric_limits<float>::max()) return std::nullopt;
        if (ray.y < -1.0e-8f) exit = std::min(exit, (origin.y + maxOffset + 1.0f) / -ray.y);
        else if (ray.y > 1.0e-8f) exit = std::min(exit, (height_ + maxOffset + 1.0f - origin.y) / ray.y);
        if (exit < enter) return std::nullopt;
        // Traverse grid cells in ray order, intersecting both mesh triangles.
        const auto point = [&](int x, int z) {
            return glm::vec3{-half + x * spacing, values[static_cast<std::size_t>(z) * resolution_ + x], -half + z * spacing};
        };
        const auto triangle = [&](const glm::vec3 a, const glm::vec3 b, const glm::vec3 c) -> std::optional<float> {
            const glm::vec3 e1 = b - a, e2 = c - a, p = glm::cross(ray, e2);
            const float det = glm::dot(e1, p);
            if (std::abs(det) < 1.0e-8f) return std::nullopt;
            const glm::vec3 t = origin - a;
            const float u = glm::dot(t, p) / det;
            if (u < 0.0f || u > 1.0f) return std::nullopt;
            const glm::vec3 q = glm::cross(t, e1);
            const float v = glm::dot(ray, q) / det;
            if (v < 0.0f || u + v > 1.0f) return std::nullopt;
            const float distance = glm::dot(e2, q) / det;
            return distance >= enter && distance <= exit ? std::optional<float>{distance} : std::nullopt;
        };
        const glm::vec3 start = origin + ray * enter;
        int x = std::clamp(static_cast<int>(std::floor((start.x + half) / spacing)), 0, resolution_ - 2);
        int z = std::clamp(static_cast<int>(std::floor((start.z + half) / spacing)), 0, resolution_ - 2);
        const int sx = (ray.x > 0) - (ray.x < 0), sz = (ray.z > 0) - (ray.z < 0);
        const auto next = [&](int cell, int step, float base, float d) {
            return step == 0 ? std::numeric_limits<float>::infinity() :
                (-half + (cell + (step > 0 ? 1 : 0)) * spacing - base) / d;
        };
        float tx = next(x, sx, origin.x, ray.x), tz = next(z, sz, origin.z, ray.z);
        const float dx = sx ? spacing / std::abs(ray.x) : std::numeric_limits<float>::infinity();
        const float dz = sz ? spacing / std::abs(ray.z) : std::numeric_limits<float>::infinity();
        while (x >= 0 && x < resolution_ - 1 && z >= 0 && z < resolution_ - 1) {
            const glm::vec3 a = point(x, z), b = point(x + 1, z), c = point(x, z + 1), d = point(x + 1, z + 1);
            const auto first = triangle(a, b, c), second = triangle(d, c, b);
            if (first || second) {
                const float distance = std::min(first.value_or(std::numeric_limits<float>::infinity()),
                                                second.value_or(std::numeric_limits<float>::infinity()));
                return origin + ray * distance;
            }
            if (std::min(tx, tz) > exit || (sx == 0 && sz == 0)) break;
            if (tx < tz) { x += sx; tx += dx; }
            else { z += sz; tz += dz; }
        }
        return std::nullopt;
    }

    void TerrainInstance::generate() const {
        const int n = resolution_;
        heights_.assign(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), 0.0f);
        const auto seed = static_cast<uint32_t>(seed_);
        const float spacing = size_ / static_cast<float>(n - 1);
        // Raw shape, then normalised so Height is the real relief.
        const bool rugged = ruggedness_ > 0.0f;
        const auto smoothstep = [](const float a, const float b, const float x) {
            const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };
        // Where the ground is mountain (0..1), kept for the second pass.
        std::vector<float> mountain;
        if (rugged)
            mountain.resize(heights_.size());
        float low = 1.0e9f, high = -1.0e9f;
        for (int z = 0; z < n; ++z)
            for (int x = 0; x < n; ++x) {
                const float wx = -0.5f * size_ + static_cast<float>(x) * spacing;
                const float wz = -0.5f * size_ + static_cast<float>(z) * spacing;
                const float u = wx / hillScale_;
                const float v = wz / hillScale_;
                // Broad valleys and hills, ridges on top, fine detail.
                const float broad = fbm(u * 0.35f, v * 0.35f, seed, 3);
                const float hills = fbm(u, v, seed + 1U, 5);
                const float crests = ridged(u * 0.7f, v * 0.7f, seed + 2U, 4);
                float h = broad * 0.9f + hills * 0.6f + crests * 0.55f * std::clamp(broad + 0.6f, 0.0f, 1.0f);
                if (rugged) {
                    // High ground turns to mountain: knife-edge ridges, and
                    // smaller crags along their flanks.
                    const float m = smoothstep(-0.05f, 0.45f, broad);
                    const float jag = ridged(u * 1.9f, v * 1.9f, seed + 5U, 5);
                    const float crags = ridged(u * 6.0f, v * 6.0f, seed + 9U, 3);
                    h += ruggedness_ * m * (jag * 1.1f + crags * 0.25f);
                    mountain[static_cast<std::size_t>(z) * n + x] = m;
                }
                heights_[static_cast<std::size_t>(z) * n + x] = h;
                low = std::min(low, h);
                high = std::max(high, h);
            }
        const float range = std::max(high - low, 1.0e-4f);
        // The spawn area eases to the height the centre would have had.
        const int centre = n / 2;
        const float centreHeight = (heights_[static_cast<std::size_t>(centre) * n + centre] - low) / range * height_;
        for (int z = 0; z < n; ++z)
            for (int x = 0; x < n; ++x) {
                float &h = heights_[static_cast<std::size_t>(z) * n + x];
                h = (h - low) / range * height_;
                if (rugged) {
                    // Stepped rock bands: a ledge for most of each step, then
                    // a face several times steeper up to the next, with the
                    // band heights wandering so ledges are not contour lines.
                    const float wx = -0.5f * size_ + static_cast<float>(x) * spacing;
                    const float wz = -0.5f * size_ + static_cast<float>(z) * spacing;
                    const float amount = ruggedness_ * mountain[static_cast<std::size_t>(z) * n + x];
                    const float band = std::max(height_ / 12.0f, 0.5f);
                    const float warp = fbm(wx / (hillScale_ * 0.25f), wz / (hillScale_ * 0.25f), seed + 13U, 3) *
                                       band * 0.8f;
                    const float t = (h + warp) / band;
                    const float step = std::floor(t);
                    const float stepped = (step + smoothstep(0.62f, 0.92f, t - step)) * band - warp;
                    h += (stepped - h) * amount * 0.9f;
                    // Metre-scale crags on top.
                    h += amount * (ridged(wx / 18.0f, wz / 18.0f, seed + 17U, 2) - 0.25f) * height_ * 0.015f;
                }
                if (flatRadius_ > 0.0f) {
                    const float wx = -0.5f * size_ + static_cast<float>(x) * spacing;
                    const float wz = -0.5f * size_ + static_cast<float>(z) * spacing;
                    const float d = std::sqrt(wx * wx + wz * wz);
                    float t = std::clamp((d - flatRadius_) / (flatRadius_ * 1.5f), 0.0f, 1.0f);
                    t = t * t * (3.0f - 2.0f * t);
                    h = centreHeight + (h - centreHeight) * t;
                }
            }
        for (const auto &[index, offset] : sculptEdits_)
            heights_[index] += offset;
        generated_ = version_;
    }

    const std::vector<float> &TerrainInstance::heights() const {
        if (generated_ != version_)
            generate();
        return heights_;
    }

    bool TerrainInstance::sampleSurface(const float x, const float z, float &height, glm::vec3 &normal) const {
        const float half = 0.5f * size_;
        if (!std::isfinite(x) || !std::isfinite(z) || std::abs(x) > half || std::abs(z) > half)
            return false;
        height = heightAt(x, z);
        normal = normalAt(x, z);
        return true;
    }

    float TerrainInstance::heightAt(float x, float z) const {
        // Not a place: answer for the centre rather than index off the grid.
        if (!std::isfinite(x)) x = 0.0f;
        if (!std::isfinite(z)) z = 0.0f;
        const std::vector<float> &h = heights();
        const int n = resolution_;
        const float spacing = size_ / static_cast<float>(n - 1);
        const float gx = std::clamp((x + 0.5f * size_) / spacing, 0.0f, static_cast<float>(n - 1));
        const float gz = std::clamp((z + 0.5f * size_) / spacing, 0.0f, static_cast<float>(n - 1));
        const int x0 = std::min(static_cast<int>(gx), n - 2);
        const int z0 = std::min(static_cast<int>(gz), n - 2);
        const float fx = gx - static_cast<float>(x0);
        const float fz = gz - static_cast<float>(z0);
        const auto at = [&](const int ix, const int iz) { return h[static_cast<std::size_t>(iz) * n + ix]; };
        // The same split as the mesh's triangles, so feet meet the surface.
        if (fx + fz <= 1.0f)
            return at(x0, z0) + (at(x0 + 1, z0) - at(x0, z0)) * fx + (at(x0, z0 + 1) - at(x0, z0)) * fz;
        return at(x0 + 1, z0 + 1) + (at(x0, z0 + 1) - at(x0 + 1, z0 + 1)) * (1.0f - fx) +
               (at(x0 + 1, z0) - at(x0 + 1, z0 + 1)) * (1.0f - fz);
    }

    glm::vec3 TerrainInstance::normalAt(float x, float z) const {
        if (!std::isfinite(x)) x = 0.0f;
        if (!std::isfinite(z)) z = 0.0f;
        const float e = size_ / static_cast<float>(resolution_ - 1);
        const float dx = heightAt(x + e, z) - heightAt(x - e, z);
        const float dz = heightAt(x, z + e) - heightAt(x, z - e);
        return glm::normalize(glm::vec3{-dx, 2.0f * e, -dz});
    }

    ForestInstance::ForestInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}
    void ForestInstance::setTreeAsset(std::string assetId) { treeAsset_ = std::move(assetId); changed(); }
    void ForestInstance::setCount(const int trees) {
        if (trees < 0 || trees > 500000)
            throw std::invalid_argument("Count must be between 0 and 500000");
        count_ = trees;
        changed();
    }
    void ForestInstance::setSeed(const int seed) { seed_ = seed; changed(); }
    void ForestInstance::setMinScale(const float scale) { minScale_ = checked(scale, 0.01f, 100.0f, "MinScale"); changed(); }
    void ForestInstance::setMaxScale(const float scale) { maxScale_ = checked(scale, 0.01f, 100.0f, "MaxScale"); changed(); }
    void ForestInstance::setMaxSlope(const float degrees) { maxSlope_ = checked(degrees, 0.0f, 90.0f, "MaxSlope"); changed(); }
    void ForestInstance::setClearRadius(const float metres) { clearRadius_ = checked(metres, 0.0f, 100000.0f, "ClearRadius"); changed(); }
    void ForestInstance::setLod1Distance(const float metres) { lod1Distance_ = checked(metres, 0.0f, 100000.0f, "Lod1Distance"); }
    void ForestInstance::setLod2Distance(const float metres) { lod2Distance_ = checked(metres, 0.0f, 100000.0f, "Lod2Distance"); }
    void ForestInstance::setBillboardDistance(const float metres) { billboardDistance_ = checked(metres, 0.0f, 100000.0f, "BillboardDistance"); }
    void ForestInstance::setDrawDistance(const float metres) { drawDistance_ = checked(metres, 0.0f, 100000.0f, "DrawDistance"); }
    void ForestInstance::setWindSway(const float value) { windSway_ = checked(value, 0.0f, 10.0f, "WindSway"); }
    void ForestInstance::setLeafFlutter(const float value) { leafFlutter_ = checked(value, 0.0f, 10.0f, "LeafFlutter"); }

    const std::vector<ForestInstance::Tree> &ForestInstance::trees() const {
        place();
        return trees_;
    }

    void ForestInstance::place() const {
        const auto *terrain = dynamic_cast<const TerrainInstance *>(parent());
        if (terrain == nullptr) {
            trees_.clear();
            placedTerrain_ = nullptr;
            return;
        }
        if (placedTerrain_ == terrain && placedVersion_ == version_ && placedTerrainVersion_ == terrain->version())
            return;
        placedTerrain_ = terrain;
        placedVersion_ = version_;
        placedTerrainVersion_ = terrain->version();
        trees_.clear();
        for (Tree tree : placed_) {
            tree.position.y = terrain->heightAt(tree.position.x, tree.position.z) - 0.1f;
            trees_.push_back(tree);
        }
        const auto seed = static_cast<uint32_t>(seed_) * 2654435761U;
        const auto next = [](uint32_t h) {
            h ^= h >> 16;
            h *= 0x7feb352dU;
            h ^= h >> 15;
            h *= 0x846ca68bU;
            h ^= h >> 16;
            return h;
        };
        const auto unit = [](const uint32_t h) { return static_cast<float>(h & 0xffffffU) / 16777215.0f; };
        const float half = terrain->size() * 0.5f - 2.0f;
        const float minSlopeY = std::cos(maxSlope_ * 0.0174532925f);
        trees_.reserve(placed_.size() + static_cast<std::size_t>(count_));
        // Rejection sampling over a density map: woods with clearings, and
        // thinner cover toward the hill tops.
        const uint32_t attempts = static_cast<uint32_t>(count_) * 8U + 64U;
        const std::size_t wanted = placed_.size() + static_cast<std::size_t>(count_);
        for (uint32_t attempt = 0; trees_.size() < wanted && attempt < attempts; ++attempt) {
            const uint32_t h = next(seed ^ next(attempt * 4U + 1U));
            const float x = (unit(h) * 2.0f - 1.0f) * half;
            const float z = (unit(next(h + 1U)) * 2.0f - 1.0f) * half;
            if (x * x + z * z < clearRadius_ * clearRadius_)
                continue;
            if (terrain->normalAt(x, z).y < minSlopeY)
                continue;
            const float y = terrain->heightAt(x, z);
            const float density = fbm(x / 260.0f, z / 260.0f, seed + 17U, 3) * 0.5f + 0.5f;
            const float altitude = terrain->height() > 0.0f ? y / terrain->height() : 0.0f;
            const float woods = std::clamp((density - 0.36f) / 0.2f, 0.0f, 1.0f);
            const float tops = std::clamp((altitude - 0.75f) / 0.25f, 0.0f, 1.0f);
            if (unit(next(h + 2U)) > woods * woods * (3.0f - 2.0f * woods) * (1.0f - 0.6f * tops))
                continue;
            trees_.push_back({
                .position = {x, y - 0.1f, z},
                .yaw = unit(next(h + 3U)) * 6.2831853f,
                .scale = minScale_ + (maxScale_ - minScale_) * unit(next(h + 4U)),
                .variant = next(h + 5U),
            });
        }
    }

    void ForestInstance::placeTree(const glm::vec2 position, const float scale, const float yaw, const uint32_t variant) {
        if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(yaw))
            throw std::invalid_argument("tree position and yaw must be finite");
        checked(scale, 0.01f, 100.0f, "scale");
        placed_.push_back({.position = {position.x, 0.0f, position.y}, .yaw = yaw, .scale = scale, .variant = variant});
        changed();
    }

    void ForestInstance::clearPlacedTrees() {
        placed_.clear();
        changed();
    }

    void ForestInstance::setHandPlacedTrees(std::vector<Tree> trees) {
        for (const Tree &tree : trees) {
            if (!std::isfinite(tree.position.x) || !std::isfinite(tree.position.z) || !std::isfinite(tree.yaw))
                throw std::invalid_argument("tree position and yaw must be finite");
            checked(tree.scale, 0.01f, 100.0f, "scale");
        }
        placed_ = std::move(trees);
        for (Tree &tree : placed_)
            tree.position.y = 0.0f;
        changed();
    }

    std::vector<ForestInstance::Tree> ForestInstance::treesNear(const glm::vec3 position, const float radius) const {
        std::vector<Tree> result;
        float largest = maxScale_;
        for (const Tree &tree : placed_)
            largest = std::max(largest, tree.scale);
        const float reach = radius + kTrunkRadius * largest;
        for (const Tree &tree : trees()) {
            const glm::vec2 d{tree.position.x - position.x, tree.position.z - position.z};
            if (glm::dot(d, d) <= reach * reach)
                result.push_back(tree);
        }
        return result;
    }

    GrassInstance::GrassInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}

    void GrassInstance::addInteraction(const glm::vec3 position, const float radius, const float pressure, const bool blood) {
        if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
            throw std::invalid_argument("grass interaction position must be finite");
        checked(radius, 0.01f, 10.0f, "grass interaction radius");
        checked(pressure, 0.0f, 1.0f, "grass interaction pressure");
        if (interactions_.size() < 256) interactions_.push_back({position, radius, pressure, blood});
    }

    void GrassInstance::addStain(const glm::vec3 position, const float radius, const float amount) {
        if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
            throw std::invalid_argument("grass stain position must be finite");
        checked(radius, 0.01f, 5.0f, "grass stain radius");
        checked(amount, 0.0f, 1.0f, "grass stain amount");
        if (stains_.size() >= kMaxStains) {
            stains_.erase(stains_.begin());
            ++stainEpoch_;
        }
        stains_.push_back({position, radius, amount, ++stainSerial_});
    }

    void GrassInstance::clearStains() {
        if (stains_.empty()) return;
        stains_.clear();
        ++stainEpoch_;
    }

    GrassInstance::Response GrassInstance::responseAt(const glm::vec3 position, const std::vector<Interaction> &interactions) {
        Response response;
        for (const Interaction &interaction : interactions) {
            const glm::vec2 delta{position.x - interaction.position.x, position.z - interaction.position.z};
            const float distance = glm::length(delta);
            if (distance >= interaction.radius || std::abs(position.y - interaction.position.y) > 1.0f) continue;
            const float influence = interaction.pressure * (1.0f - distance / interaction.radius);
            if (influence > response.pressure) {
                response.pressure = influence;
                response.direction = distance > 1e-4f ? delta / distance : glm::vec2{1.0f, 0.0f};
            }
            if (interaction.blood) response.blood = std::max(response.blood, influence);
        }
        return response;
    }
    void GrassInstance::setDensity(const float clumps) { density_ = checked(clumps, 0.0f, 80.0f, "Density"); ++version_; }
    void GrassInstance::setRadius(const float metres) { radius_ = checked(metres, 1.0f, 200.0f, "Radius"); ++version_; }
    void GrassInstance::setBladeHeight(const float metres) { bladeHeight_ = checked(metres, 0.01f, 10.0f, "BladeHeight"); ++version_; }
    void GrassInstance::setFlowers(const float amount) { flowers_ = checked(amount, 0.0f, 1.0f, "Flowers"); ++version_; }
    void GrassInstance::setSeed(const int seed) { seed_ = seed; ++version_; }
    void GrassInstance::setColor(const glm::vec3 color) {
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(color[i]) || color[i] < 0.0f)
                throw std::invalid_argument("Color must be finite and not negative");
        color_ = color;
    }
    void GrassInstance::setWindSway(const float value) { windSway_ = checked(value, 0.0f, 10.0f, "WindSway"); }
    void GrassInstance::setMaxSlope(const float degrees) { maxSlope_ = checked(degrees, 0.0f, 90.0f, "MaxSlope"); ++version_; }
}
