#include "engine/fluid/water_body.hxx"

#include <algorithm>
#include <cmath>
#include <future>
#include <limits>
#include <numbers>
#include <stdexcept>

#include "engine/render/landscape_instances.hxx"

namespace york::engine {
    namespace {
        bool finite(const glm::vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

        float checked(const float value, const float lo, const float hi, const char *what) {
            if (!std::isfinite(value)) throw std::invalid_argument(std::string{what} + " must be finite");
            return std::clamp(value, lo, hi);
        }
    }

    WaterBodyInstance::WaterBodyInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)} {
        addClassAttribute(ClassAttribute::Renderable);
    }

    WaterBodyInstance::~WaterBodyInstance() { materialGone_.disconnect(); }

    void WaterBodyInstance::setPosition(const glm::vec3 position) {
        if (!finite(position)) throw std::invalid_argument("Position must be finite");
        position_ = position;
    }

    void WaterBodyInstance::setSize(const glm::vec3 size) {
        if (!finite(size)) throw std::invalid_argument("Size must be finite");
        size_ = glm::clamp(size, glm::vec3{0.1f}, glm::vec3{1.0e6f});
        invalidate(); // the depth changes how waves travel
    }

    void WaterBodyInstance::setMaterial(FluidMaterialInstance *material) {
        materialGone_.disconnect();
        material_ = material;
        if (material_ != nullptr)
            materialGone_ = material_->Destroying.connect([this](Instance *) {
                material_ = nullptr;
                materialGone_.disconnect();
            });
    }

    const FluidMaterialInstance *WaterBodyInstance::effectiveMaterial() const {
        if (material_ != nullptr && !material_->isDestroyed()) return material_;
        for (const Instance *child : children())
            if (const auto *found = dynamic_cast<const FluidMaterialInstance *>(child)) return found;
        return nullptr;
    }

    float WaterBodyInstance::density() const {
        const FluidMaterialInstance *material = effectiveMaterial();
        return material != nullptr ? material->density() : 1000.0f;
    }

    void WaterBodyInstance::setWindSpeed(const float metresPerSecond) {
        waves_.windSpeed = checked(metresPerSecond, 0.0f, 60.0f, "WindSpeed");
        invalidate();
    }

    float WaterBodyInstance::windDirection() const noexcept {
        return waves_.windDirection * 180.0f / std::numbers::pi_v<float>;
    }

    void WaterBodyInstance::setWindDirection(const float degrees) {
        waves_.windDirection = checked(degrees, -3600.0f, 3600.0f, "WindDirection") * std::numbers::pi_v<float> / 180.0f;
        invalidate();
    }

    void WaterBodyInstance::setFetch(const float metres) {
        waves_.fetch = checked(metres, 100.0f, 1.0e6f, "Fetch");
        invalidate();
    }

    void WaterBodyInstance::setWaveScale(const float scale) {
        waves_.amplitudeScale = checked(scale, 0.0f, 10.0f, "WaveScale");
        invalidate();
    }

    void WaterBodyInstance::setSeed(const int seed) {
        waves_.seed = static_cast<std::uint32_t>(seed);
        invalidate();
    }

    void WaterBodyInstance::setCurrent(const glm::vec3 current) {
        if (!finite(current)) throw std::invalid_argument("Current must be finite");
        current_ = current;
        water_.reset(); // the direction it flows may have changed
    }

    void WaterBodyInstance::setFlow(const bool enabled) {
        flow_ = enabled;
        water_.reset();
    }

    void WaterBodyInstance::setCellSize(const float metres) {
        cellSize_ = checked(metres, 0.1f, 100.0f, "CellSize");
        water_.reset();
    }

    void WaterBodyInstance::setFlowRate(const float cubicMetresPerSecond) {
        flowRate_ = checked(cubicMetresPerSecond, 0.0f, 1.0e6f, "FlowRate");
        water_.reset();
    }

    void WaterBodyInstance::setBedSlope(const float metresPerMetre) {
        bedSlope_ = checked(metresPerMetre, 0.0f, 0.5f, "BedSlope");
        water_.reset();
    }

    void WaterBodyInstance::setRoughness(const float manning) {
        roughness_ = checked(manning, 0.0f, 0.2f, "Roughness");
        water_.reset();
    }

    int WaterBodyInstance::upstreamSide() const noexcept {
        if (std::abs(current_.x) >= std::abs(current_.z)) return current_.x >= 0.0f ? 0 : 1;
        return current_.z >= 0.0f ? 2 : 3;
    }

    void WaterBodyInstance::setUseTerrain(const bool enabled) {
        useTerrain_ = enabled;
        invalidate();
    }

    void WaterBodyInstance::setTerrain(const TerrainInstance *terrain) {
        if (terrain_ == terrain) return;
        terrain_ = terrain;
        wetArea_ = 0.0f;
        terrainLowest_ = bedLevel();
        if (terrain_ != nullptr) {
            // The lowest ground under the water, from a coarse look.
            float lowest = std::numeric_limits<float>::max();
            constexpr int n = 48;
            for (int j = 0; j <= n; ++j)
                for (int i = 0; i <= n; ++i)
                    lowest = std::min(lowest, terrain_->heightAt(position_.x + size_.x * (static_cast<float>(i) / n - 0.5f),
                                                                 position_.z + size_.z * (static_cast<float>(j) / n - 0.5f)));
            terrainLowest_ = lowest;
        }
        water_.reset();
    }

    float WaterBodyInstance::lowestBed() const noexcept {
        if (useTerrain_ && terrain_ != nullptr) return std::min(terrainLowest_, bedLevel());
        if (!flow_) return bedLevel();
        const float length = (upstreamSide() < 2 ? size_.x : size_.z);
        return bedLevel() - bedSlope_ * length;
    }

    void WaterBodyInstance::buildField() {
        // Cells no smaller than keeps the grid within a quarter million.
        const float cell = std::max(cellSize_, std::sqrt(size_.x * size_.z / 262144.0f));
        fluid::WaterFieldSettings settings;
        settings.nx = std::max(2, static_cast<int>(std::ceil(size_.x / cell)));
        settings.nz = std::max(2, static_cast<int>(std::ceil(size_.z / cell)));
        settings.cell = cell;
        settings.origin = {position_.x - size_.x * 0.5f, position_.z - size_.z * 0.5f};
        settings.manning = roughness_;
        const int up = upstreamSide();
        const bool moving = glm::length(glm::vec2{current_.x, current_.z}) > 1.0e-4f;
        if (moving) settings.open[static_cast<std::size_t>(up ^ 1)] = true;
        std::vector<float> bed(static_cast<std::size_t>(settings.nx) * static_cast<std::size_t>(settings.nz));
        for (int j = 0; j < settings.nz; ++j)
            for (int i = 0; i < settings.nx; ++i) {
                const float x = (static_cast<float>(i) + 0.5f) * cell, z = (static_cast<float>(j) + 0.5f) * cell;
                // Distance downstream from the upstream edge.
                float along = 0.0f;
                switch (up) {
                    case 0: along = x; break;
                    case 1: along = size_.x - x; break;
                    case 2: along = z; break;
                    default: along = size_.z - z; break;
                }
                if (useTerrain_ && terrain_ != nullptr) {
                    bed[static_cast<std::size_t>(j * settings.nx + i)] =
                        terrain_->heightAt(settings.origin.x + x, settings.origin.y + z);
                    continue;
                }
                bed[static_cast<std::size_t>(j * settings.nx + i)] = bedLevel() - bedSlope_ * along;
            }
        water_ = std::make_unique<fluid::WaterField>(settings, std::move(bed), restLevel());
        if (moving && flowRate_ > 0.0f) water_->setSideSource(up, flowRate_);
    }

    float WaterBodyInstance::wetArea() const {
        if (!(useTerrain_ && terrain_ != nullptr)) return size_.x * size_.z;
        // Over real ground the water lies only where the ground is under its
        // level: counted on a grid, cached by the caller (take()).
        constexpr int n = 64;
        int wet = 0;
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i)
                if (terrain_->heightAt(position_.x + size_.x * ((static_cast<float>(i) + 0.5f) / n - 0.5f),
                                       position_.z + size_.z * ((static_cast<float>(j) + 0.5f) / n - 0.5f)) < restLevel())
                    ++wet;
        return std::max(size_.x * size_.z * static_cast<float>(wet) / (n * n), 1.0f);
    }

    bool WaterBodyInstance::take(const float x, const float z, const std::uint64_t units) {
        if (!covers(x, z)) return false;
        takenUnits_ += units;
        constexpr std::uint64_t kPerFieldUnit = 1000000; // 1e-9 m^3 over 1e-15 m^3
        carry_ += units;
        const std::uint64_t whole = carry_ / kPerFieldUnit;
        carry_ %= kPerFieldUnit;
        if (whole == 0) return true;
        if (flow_) {
            if (!water_) buildField();
            water_->exchange(x, z, static_cast<double>(whole) * 1.0e-9);
        } else {
            if (wetArea_ <= 0.0f) wetArea_ = wetArea();
            rise_ += static_cast<float>(static_cast<double>(whole) * 1.0e-9 / wetArea_);
            field_.reset(); // the waves' rest level moved with it (cheap to rebuild)
        }
        return true;
    }

    double WaterBodyInstance::give(const float x, const float z, const double cubicMetres) {
        if (!covers(x, z) || !(cubicMetres > 0.0)) return 0.0;
        if (flow_) {
            if (!water_) buildField();
            return -water_->exchange(x, z, -cubicMetres);
        }
        if (wetArea_ <= 0.0f) wetArea_ = wetArea();
        rise_ -= static_cast<float>(cubicMetres / wetArea_);
        return cubicMetres;
    }

    void WaterBodyInstance::putBack(const float x, const float z, const double cubicMetres) {
        if (!covers(x, z) || !(cubicMetres > 0.0)) return;
        if (flow_) {
            if (!water_) buildField();
            water_->exchange(x, z, cubicMetres);
        } else {
            if (wetArea_ <= 0.0f) wetArea_ = wetArea();
            rise_ += static_cast<float>(cubicMetres / wetArea_);
        }
    }

    bool WaterBodyInstance::plane(Plane &out) const {
        out.min = {position_.x - size_.x * 0.5f, position_.z - size_.z * 0.5f};
        out.max = {position_.x + size_.x * 0.5f, position_.z + size_.z * 0.5f};
        out.slopeX = out.slopeZ = 0.0f;
        out.level = restLevel();
        if (!water_) return true;
        // A flowing body: the level along each axis through the middle, where
        // there is water.
        const glm::vec2 c{position_.x, position_.z};
        const glm::vec2 q{size_.x * 0.25f, size_.z * 0.25f};
        const auto wet = [&](const float x, const float z) { return water_->depthAt(x, z) > 0.01f; };
        if (!wet(c.x, c.y)) return false;
        out.level = water_->levelAt(c.x, c.y);
        if (wet(c.x - q.x, c.y) && wet(c.x + q.x, c.y))
            out.slopeX = (water_->levelAt(c.x + q.x, c.y) - water_->levelAt(c.x - q.x, c.y)) / (2.0f * q.x);
        if (wet(c.x, c.y - q.y) && wet(c.x, c.y + q.y))
            out.slopeZ = (water_->levelAt(c.x, c.y + q.y) - water_->levelAt(c.x, c.y - q.y)) / (2.0f * q.y);
        return true;
    }

    void WaterBodyInstance::advance(const float seconds) {
        time_ += static_cast<double>(seconds);
        if (!flow_) {
            drift_ += glm::dvec2{current_.x, current_.z} * static_cast<double>(seconds);
            return;
        }
        if (!water_) buildField();
        water_->advance(seconds);
        const glm::vec2 v = water_->velocityAt(position_.x, position_.z);
        drift_ += glm::dvec2{v} * static_cast<double>(seconds);
    }

    float WaterBodyInstance::bedHeight(const float x, const float z) const {
        if (water_) return water_->bedAt(x, z);
        if (useTerrain_ && terrain_ != nullptr) return terrain_->heightAt(x, z);
        return bedLevel();
    }

    float WaterBodyInstance::depthAt(const float x, const float z) const {
        const float level = water_ ? water_->levelAt(x, z) : restLevel();
        return std::max(level - bedHeight(x, z), 0.0f);
    }

    const fluid::WaveField &WaterBodyInstance::waves() const {
        if (!field_) {
            fluid::WaveSettings settings = waves_;
            settings.depth = size_.y;
            field_ = std::make_unique<fluid::WaveField>(settings);
        }
        return *field_;
    }

    bool WaterBodyInstance::covers(const float x, const float z) const noexcept {
        return std::abs(x - position_.x) <= size_.x * 0.5f && std::abs(z - position_.z) <= size_.z * 0.5f;
    }

    // The waves are a function of the world position and the body's clock,
    // so two overlapping or neighbouring bodies with the same seed agree.
    float WaterBodyInstance::surfaceHeight(const float x, const float z) const {
        const float base = water_ ? water_->levelAt(x, z) : restLevel();
        // The waves shoal over a bed that rises toward a shore.
        const float local = (useTerrain_ && terrain_ != nullptr) || water_ ? base - bedHeight(x, z) : fluid::WaveField::kDeep;
        return base + waves().height(x, z, static_cast<float>(std::fmod(time_, 86400.0)), local);
    }

    fluid::WaveField::Sample WaterBodyInstance::surface(const float x, const float z) const {
        const float base = water_ ? water_->levelAt(x, z) : restLevel();
        const float local = (useTerrain_ && terrain_ != nullptr) || water_ ? base - bedHeight(x, z) : fluid::WaveField::kDeep;
        fluid::WaveField::Sample sample = waves().sample(x, z, static_cast<float>(std::fmod(time_, 86400.0)), local);
        sample.height += base;
        return sample;
    }

    glm::vec3 WaterBodyInstance::velocityAt(const glm::vec3 point) const {
        if (!covers(point.x, point.z) || point.y < bedHeight(point.x, point.z)) return glm::vec3{0.0f};
        const float t = static_cast<float>(std::fmod(time_, 86400.0));
        glm::vec3 flowing = current_;
        if (water_) {
            const glm::vec2 v = water_->velocityAt(point.x, point.z);
            flowing = {v.x, 0.0f, v.y};
        }
        const float level = water_ ? water_->levelAt(point.x, point.z) : restLevel();
        return flowing + waves().velocity(point.x, std::min(point.y - level, 0.0f), point.z, t);
    }

    bool WaterBodyInstance::submerged(const glm::vec3 point) const {
        return covers(point.x, point.z) && point.y >= bedHeight(point.x, point.z) &&
               point.y <= surfaceHeight(point.x, point.z);
    }

    types::MeshData WaterBodyInstance::surfaceGridMesh() {
        constexpr int n = kSurfaceQuads;
        constexpr uint32_t row = n + 1;
        types::MeshData mesh;
        mesh.vertices.resize(static_cast<std::size_t>(row) * row);
        // A real flat grid, not a pile of points: mesh upload must not weld
        // or drop it. Every frame replaces these positions.
        for (uint32_t j = 0; j < row; ++j)
            for (uint32_t i = 0; i < row; ++i) {
                types::Vertex &v = mesh.vertices[static_cast<std::size_t>(j) * row + i];
                v.position = {static_cast<float>(i), 0.0f, static_cast<float>(j)};
                v.normal = {0.0f, 1.0f, 0.0f};
                v.uv = {static_cast<float>(i) / n, static_cast<float>(j) / n};
                v.uv1 = v.uv;
                v.tangent = {1.0f, 0.0f, 0.0f, 1.0f};
            }
        mesh.indices.reserve(static_cast<std::size_t>(n) * n * 6);
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                const uint32_t a = static_cast<uint32_t>(j) * row + static_cast<uint32_t>(i);
                const uint32_t b = a + row;
                // Counter-clockwise seen from above.
                mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
            }
        mesh.primitives.push_back({0, static_cast<uint32_t>(mesh.indices.size()), std::nullopt});
        // Its own level of detail would collapse the deformed surface.
        mesh.generateLods = false;
        return mesh;
    }

    void WaterBodyInstance::setSurfaceMesh(const render::MeshId mesh, const std::optional<render::MaterialId> material) {
        surfaceMesh_ = mesh;
        surfaceMaterial_ = material;
        surface_.clear();
    }

    void WaterBodyInstance::updateSurface(const glm::vec3 focus) {
        if (surfaceMesh_.value == 0) return;
        constexpr int n = kSurfaceQuads;
        constexpr int row = n + 1;
        surface_.resize(static_cast<std::size_t>(row) * row);

        // Each axis spans the body's footprint, packed toward the point of it
        // nearest the viewer: the offset from there is s(u) = 0.05 u + 0.95 u^3
        // of the way to that side's edge, so cells grow ~ cubically outward.
        const float halfX = size_.x * 0.5f, halfZ = size_.z * 0.5f;
        const float cx = std::clamp(focus.x, position_.x - halfX, position_.x + halfX);
        const float cz = std::clamp(focus.z, position_.z - halfZ, position_.z + halfZ);
        // A view reaches only so far; beyond it the grid would be wasted.
        constexpr float kReach = 4000.0f;
        const float loX = std::max(position_.x - halfX, cx - kReach), hiX = std::min(position_.x + halfX, cx + kReach);
        const float loZ = std::max(position_.z - halfZ, cz - kReach), hiZ = std::min(position_.z + halfZ, cz + kReach);
        const auto spread = [](const int k) {
            const float u = (static_cast<float>(k) / static_cast<float>(n)) * 2.0f - 1.0f;
            const float a = std::abs(u);
            return std::copysign(0.05f * a + 0.95f * a * a * a, u);
        };
        const float t = static_cast<float>(std::fmod(time_, 86400.0));
        const bool still = windSpeed() <= 0.0f;
        // The surface texture rides the water's simulated flow, so a river reads as flowing.
        // Wrapped to a whole texture tile so the numbers stay small.
        constexpr float kTexture = 1.0f / 30.0f;
        const glm::vec2 drift{std::fmod(drift_.x, 30.0), std::fmod(drift_.y, 30.0)};
        const fluid::WaveField &sea = waves(); // built before the bands run
        const auto band = [&](const int first, const int last) {
            for (int j = first; j < last; ++j) {
                const float sj = spread(j);
                const float z = cz + (sj < 0.0f ? (cz - loZ) : (hiZ - cz)) * sj;
                for (int i = 0; i < row; ++i) {
                    const float si = spread(i);
                    const float x = cx + (si < 0.0f ? (cx - loX) : (hiX - cx)) * si;
                    types::Vertex &v = surface_[static_cast<std::size_t>(j) * row + static_cast<std::size_t>(i)];
                    glm::vec3 normal{0.0f, 1.0f, 0.0f};
                    float height = water_ ? water_->levelAt(x, z) : restLevel();
                    if (!still) {
                        const float local = (useTerrain_ && terrain_ != nullptr) || water_
                            ? height - bedHeight(x, z) : fluid::WaveField::kDeep;
                        const auto sample = sea.sample(x, z, t, local);
                        height += sample.height;
                        normal = sample.normal;
                    }
                    v.position = {x, height, z};
                    v.normal = normal;
                    v.uv = {(x - drift.x) * kTexture, (z - drift.y) * kTexture};
                    v.uv1 = v.uv;
                    const glm::vec3 tangent = glm::normalize(glm::vec3{1.0f, 0.0f, 0.0f} - normal * normal.x);
                    v.tangent = {tangent, 1.0f};
                    v.color = glm::vec4{1.0f};
                }
            }
        };
        // Rows are independent: split them over a few threads (a sea's grid is
        // 26k vertices of 16 waves each). Terrain keeps a cache it fills on
        // demand, so a body on ground stays on this thread.
        constexpr int kBands = 4;
        if (useTerrain_ || still) {
            band(0, row);
        } else {
            std::vector<std::future<void>> running;
            for (int b = 1; b < kBands; ++b)
                running.push_back(std::async(std::launch::async, band, row * b / kBands, row * (b + 1) / kBands));
            band(0, row / kBands);
            for (auto &job : running) job.get();
        }
        VisualChanged.fire();
    }

    render::RenderItem WaterBodyInstance::visualTransform() const {
        render::RenderItem item;
        if (surface_.empty()) return item; // mesh 0: not drawn
        item.mesh = surfaceMesh_;
        item.materialOverride = surfaceMaterial_;
        item.deformedVertices = surface_;
        item.waterSurface = true;
        const FluidMaterialInstance *liquid = effectiveMaterial();
        const glm::vec3 tint = liquid != nullptr ? liquid->color() : glm::vec3{0.7f, 0.9f, 0.88f};
        // Standing-water texture is near-black; lift it to the liquid's colour.
        item.color = glm::vec4{glm::clamp(tint * 0.16f / 0.035f, glm::vec3{0.0f}, glm::vec3{8.0f}), 1.0f};
        item.roughnessOverride = windSpeed() > 6.0f ? 0.06f : 0.03f;
        return item;
    }
}
