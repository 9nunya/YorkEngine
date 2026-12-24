#include "engine/fluid/water_system.hxx"

#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>
#include <type_traits>

#include "engine/fluid/water_body.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/math/pframe.hxx"

namespace york::engine {
    namespace {
        constexpr int kSamples = 8; // per axis, per collider

        // A collider's sampling box in its own frame and the shape's volume.
        struct Shape {
            glm::vec3 half{0.5f};
            float volume{1.0f};
            enum class Kind { Box, Sphere, Capsule } kind{Kind::Box};
            float radius{0.0f};
            float segment{0.0f}; // half the capsule's cylindrical length
        };

        Shape shapeOf(const physics::CollisionGeometry &geometry) {
            Shape shape;
            std::visit([&](const auto &g) {
                using T = std::decay_t<decltype(g)>;
                if constexpr (std::is_same_v<T, physics::Shapes::Box>) {
                    shape.half = glm::vec3{g.length, g.height, g.width} * 0.5f;
                    shape.volume = g.length * g.width * g.height;
                } else if constexpr (std::is_same_v<T, physics::Shapes::Sphere>) {
                    shape.kind = Shape::Kind::Sphere;
                    shape.radius = g.radius;
                    shape.half = glm::vec3{g.radius};
                    shape.volume = 4.0f / 3.0f * std::numbers::pi_v<float> * g.radius * g.radius * g.radius;
                } else if constexpr (std::is_same_v<T, physics::Shapes::Capsule>) {
                    shape.kind = Shape::Kind::Capsule;
                    shape.radius = g.radius;
                    shape.segment = g.height * 0.5f;
                    shape.half = glm::vec3{g.radius, g.height * 0.5f + g.radius, g.radius};
                    shape.volume = std::numbers::pi_v<float> * g.radius * g.radius * g.height +
                                   4.0f / 3.0f * std::numbers::pi_v<float> * g.radius * g.radius * g.radius;
                } else {
                    // A convex hull: its bounding box.
                    glm::vec3 low{1.0e30f}, high{-1.0e30f};
                    for (const glm::vec3 &p : g.points) {
                        low = glm::min(low, p);
                        high = glm::max(high, p);
                    }
                    if (g.points.empty()) low = high = glm::vec3{0.0f};
                    shape.half = (high - low) * 0.5f;
                    shape.volume = shape.half.x * shape.half.y * shape.half.z * 8.0f;
                }
            }, geometry);
            return shape;
        }

        bool inside(const Shape &shape, const glm::vec3 p) {
            switch (shape.kind) {
                case Shape::Kind::Box: return true;
                case Shape::Kind::Sphere: return glm::dot(p, p) <= shape.radius * shape.radius;
                case Shape::Kind::Capsule: {
                    const float y = std::clamp(p.y, -shape.segment, shape.segment);
                    const glm::vec3 d{p.x, p.y - y, p.z};
                    return glm::dot(d, d) <= shape.radius * shape.radius;
                }
            }
            return true;
        }

        glm::vec3 hullCentre(const physics::CollisionGeometry &geometry) {
            if (const auto *hull = std::get_if<physics::Shapes::ConvexHull>(&geometry); hull != nullptr && !hull->points.empty()) {
                glm::vec3 low{1.0e30f}, high{-1.0e30f};
                for (const glm::vec3 &p : hull->points) {
                    low = glm::min(low, p);
                    high = glm::max(high, p);
                }
                return (low + high) * 0.5f;
            }
            return glm::vec3{0.0f};
        }

        struct Accum {
            physics::BodyHandle body{};
            float volume{0.0f};
            float submerged{0.0f};
            glm::vec3 weighted{0.0f}; // submerged volume x centre
        };
    }

    WaterSystem::WaterSystem(World &world, physics::Simulation &simulation)
        : world_{world}, simulation_{simulation} {
        added_ = world_.DescendantAdded.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) track(*descendant);
        });
        removing_ = world_.DescendantRemoving.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) untrack(*descendant);
        });
        for (Instance *descendant : world_.descendants()) track(*descendant);
        ticked_ = simulation_.PreSimulation.connect([this](const float dt) { tick(dt); });
    }

    WaterSystem::~WaterSystem() {
        added_.disconnect();
        removing_.disconnect();
        ticked_.disconnect();
    }

    void WaterSystem::track(Instance &instance) {
        if (auto *terrain = dynamic_cast<TerrainInstance *>(&instance))
            if (std::ranges::find(terrains_, terrain) == terrains_.end()) terrains_.push_back(terrain);
        if (auto *water = dynamic_cast<WaterBodyInstance *>(&instance))
            if (std::ranges::find(waters_, water) == waters_.end()) {
                waters_.push_back(water);
                water->setSurfaceMesh(mesh_, material_);
            }
    }

    void WaterSystem::untrack(Instance &instance) {
        if (auto *terrain = dynamic_cast<TerrainInstance *>(&instance)) {
            std::erase(terrains_, terrain);
            for (WaterBodyInstance *water : waters_)
                if (water->terrain() == terrain) water->setTerrain(nullptr);
        }
        if (auto *water = dynamic_cast<WaterBodyInstance *>(&instance)) std::erase(waters_, water);
    }

    void WaterSystem::tick(const float seconds) {
        floating_.clear();
        // What was submerged last tick; a body that was out of the water has
        // no entry, so it splashes again on re-entry.
        submergedPrev_ = std::move(submergedNow_);
        submergedNow_.clear();
        for (WaterBodyInstance *water : waters_) {
            // The ground it lies on: the first Terrain, found once it is wanted.
            if (water->useTerrain() && water->terrain() == nullptr && !terrains_.empty())
                water->setTerrain(terrains_.front());
            else if (!water->useTerrain() && water->terrain() != nullptr)
                water->setTerrain(nullptr);
            water->advance(seconds);
            apply(*water, seconds);
        }
    }

    void WaterSystem::splash(WaterBodyInstance &water, const physics::RigidBody &body, const float entered,
                             const glm::vec3 centre, const float bodyVolume) {
        // How fast it goes in, straight down into the surface.
        const float speed = std::max(-body.linearVelocity.y, 0.0f);
        constexpr float kMinimum = 2.5f; // m/s: slower makes ripples, not spray
        if (speed < kMinimum) return;
        // The crown carries a share of the water the body pushed aside, more as
        // it goes in faster (none until kMinimum, a tenth by 8.5 m/s): that
        // volume leaves the water (to the unit) and is the spray's.
        const double wanted = static_cast<double>(entered) * 0.1 * std::min((speed - kMinimum) / 6.0, 1.0);
        if (wanted < 1.0e-7) return;
        const float x = centre.x, z = centre.z;
        if (!water.covers(x, z)) return;
        if (splashFluid_ == nullptr) {
            auto made = std::make_unique<FluidInstance>("Splash");
            splashFluid_ = made.get();
            splashGone_ = splashFluid_->Destroying.connect([this](Instance *) {
                splashFluid_ = nullptr;
                splashGone_.disconnect();
            });
            splashFluid_->setStainsEnabled(false);
            if (const FluidMaterialInstance *liquid = water.effectiveMaterial())
                splashFluid_->setMaterial(const_cast<FluidMaterialInstance *>(liquid));
            world_.addChild(std::move(made));
        }
        const double taken = water.give(x, z, wanted);
        if (taken <= 0.0) return;
        // A crown: six jets from a ring just outside the body (not from inside
        // it, where the drops would strike it at once), thrown outward and up.
        // Crown drops are millimetres across; a splash's volume is more than
        // the finest drops' count allows, so the spray is 2-12 mm.
        // (Sized from the whole body: at the moment of entry little of it is under.)
        const float ring = 0.78f * std::cbrt(std::max(bodyVolume, 1.0e-6f)) + 0.12f;
        constexpr int kJets = 6;
        double sprayed = 0.0;
        for (int jet = 0; jet < kJets; ++jet) {
            const float angle = 2.0f * std::numbers::pi_v<float> * static_cast<float>(jet) / static_cast<float>(kJets);
            const glm::vec3 out{std::cos(angle), 0.0f, std::sin(angle)};
            const glm::vec3 origin = glm::vec3{x, 0.0f, z} + out * ring +
                                     glm::vec3{0.0f, water.surfaceHeight(x + out.x * ring, z + out.z * ring) + 0.05f, 0.0f};
            splashFluid_->emitSpray(origin, (out * 0.6f + glm::vec3{0.0f, 1.0f, 0.0f}) * (0.4f * speed),
                                    static_cast<float>(taken / kJets), 0.5f, 0.002f, 0.012f);
            sprayed += std::min(splashFluid_->lastSprayVolume(), taken / kJets);
        }
        // What became droplets is the spray's; any the cap left out goes back.
        water.putBack(x, z, taken - sprayed);
        splashed_ += sprayed;
    }

    void WaterSystem::apply(WaterBodyInstance &water, const float seconds) {
        const float reach = water.waves().maxHeight();
        const glm::vec3 half = water.size() * 0.5f;
        const glm::vec3 low{water.position().x - half.x, water.lowestBed(), water.position().z - half.z};
        const glm::vec3 high{water.position().x + half.x, water.restLevel() + reach + (water.flow() ? water.size().y : 0.0f),
                             water.position().z + half.z};
        const physics::ColliderProbe probe = simulation_.probeRegion(low, high, {.includeSensors = false});

        const glm::vec3 gravity = simulation_.gravity();
        const float g = glm::length(gravity);
        if (g < 1.0e-4f) return;
        const glm::vec3 up = -gravity / g;
        const float density = water.density();
        const float level = water.restLevel();
        // Flowing water has its own level cell by cell (a river falls downstream,
        // a feed piles it up): no shortcut from the rest level, and look higher.
        const bool flows = water.field() != nullptr;

        std::map<physics::BodyHandle, Accum> bodies;
        for (const physics::ColliderProbe::Entry &entry : probe.entries()) {
            if (!entry.dynamic) continue;
            const Shape shape = shapeOf(entry.collider.geometry);
            if (shape.volume <= 0.0f) continue;
            const PFrame frame = compose(entry.pose, entry.collider.localPose);
            const glm::vec3 offset = hullCentre(entry.collider.geometry);

            Accum &accum = bodies[entry.body];
            accum.body = entry.body;
            accum.volume += shape.volume;

            // Wholly above the highest wave: dry. Wholly inside the water box
            // and under the lowest wave: wet through, no sampling needed.
            if (!flows && entry.minimum.y > level + reach) continue;
            const bool within = entry.minimum.x >= low.x && entry.maximum.x <= high.x &&
                                entry.minimum.z >= low.z && entry.maximum.z <= high.z &&
                                entry.minimum.y >= water.lowestBed();
            if (within && !flows && entry.maximum.y < level - reach) {
                accum.submerged += shape.volume;
                accum.weighted += shape.volume * frame.transformPoint(offset);
                continue;
            }

            // The surface over the collider, from a 3 x 3 grid of the waves
            // (a body is smaller than the waves that matter to its buoyancy;
            // a long hull sees them change along its length), bilinear between.
            float grid[3][3];
            const glm::vec2 corner{entry.minimum.x, entry.minimum.z};
            const glm::vec2 extent = glm::max(glm::vec2{entry.maximum.x - entry.minimum.x, entry.maximum.z - entry.minimum.z},
                                              glm::vec2{1.0e-3f});
            for (int gz = 0; gz < 3; ++gz)
                for (int gx = 0; gx < 3; ++gx)
                    grid[gz][gx] = water.surfaceHeight(corner.x + extent.x * 0.5f * static_cast<float>(gx),
                                                       corner.y + extent.y * 0.5f * static_cast<float>(gz));
            const auto surfaceAt = [&](const float x, const float z) {
                const float u = std::clamp((x - corner.x) / extent.x, 0.0f, 1.0f) * 2.0f;
                const float v = std::clamp((z - corner.y) / extent.y, 0.0f, 1.0f) * 2.0f;
                const int ix = std::min(static_cast<int>(u), 1), iz = std::min(static_cast<int>(v), 1);
                const float fx = u - static_cast<float>(ix), fz = v - static_cast<float>(iz);
                return glm::mix(glm::mix(grid[iz][ix], grid[iz][ix + 1], fx),
                                glm::mix(grid[iz + 1][ix], grid[iz + 1][ix + 1], fx), fz);
            };
            // A sample stands for a cell of the collider; how much of it is
            // under the surface varies smoothly across the cell's height in
            // the world (not on/off), so the submerged volume, and the force,
            // change continuously as the body moves instead of in steps.
            const glm::vec3 cell = shape.half * 2.0f / static_cast<float>(kSamples);
            const float cellHeight = std::max(
                std::abs((frame.rotation * glm::vec3{cell.x, 0.0f, 0.0f}).y) +
                    std::abs((frame.rotation * glm::vec3{0.0f, cell.y, 0.0f}).y) +
                    std::abs((frame.rotation * glm::vec3{0.0f, 0.0f, cell.z}).y), 1.0e-4f);

            int counted = 0;
            float wet = 0.0f;
            glm::vec3 wetSum{0.0f};
            for (int iz = 0; iz < kSamples; ++iz)
                for (int iy = 0; iy < kSamples; ++iy)
                    for (int ix = 0; ix < kSamples; ++ix) {
                        const glm::vec3 unit{(static_cast<float>(ix) + 0.5f) / kSamples * 2.0f - 1.0f,
                                             (static_cast<float>(iy) + 0.5f) / kSamples * 2.0f - 1.0f,
                                             (static_cast<float>(iz) + 0.5f) / kSamples * 2.0f - 1.0f};
                        const glm::vec3 local = offset + unit * shape.half;
                        if (!inside(shape, local - offset)) continue;
                        ++counted;
                        const glm::vec3 world = frame.transformPoint(local);
                        if (!water.covers(world.x, world.z) || world.y < water.bedHeight(world.x, world.z)) continue;
                        const float fraction = std::clamp((surfaceAt(world.x, world.z) - world.y) / cellHeight + 0.5f, 0.0f, 1.0f);
                        wet += fraction;
                        wetSum += fraction * world;
                    }
            if (counted == 0 || wet <= 0.0f) continue;
            const float submerged = shape.volume * wet / static_cast<float>(counted);
            accum.submerged += submerged;
            accum.weighted += submerged * (wetSum / wet);
        }

        for (const auto &[handle, accum] : bodies) {
            if (accum.submerged <= 1.0e-7f) continue;
            const physics::RigidBody *body = simulation_.body(handle);
            if (body == nullptr || body->mode != physics::BodyMode::Dynamic) continue;
            const glm::vec3 centre = accum.weighted / accum.submerged;

            const glm::vec3 buoyancy = up * (density * g * accum.submerged);
            simulation_.applyForce(handle, buoyancy, centre);

            // Drag against the water's own motion at the centre.
            const glm::vec3 arm = centre - (body->worldPose.position + body->worldPose.rotation * body->massProperties.center);
            const glm::vec3 velocity = body->linearVelocity + glm::cross(body->angularVelocity, arm);
            const glm::vec3 relative = velocity - water.velocityAt(centre);
            const float speed = glm::length(relative);
            glm::vec3 drag{0.0f};
            if (speed > 1.0e-4f && seconds > 0.0f) {
                const float size = std::cbrt(accum.submerged);
                const float area = size * size;
                // Quadratic drag (separation) plus a linear term: a body moving
                // in water makes waves, which takes energy in proportion to its
                // speed, so a float settles instead of bobbing for ever. The
                // coefficient is rho A sqrt(g L): about 0.4 of critical damping
                // for a cube heaving.
                float magnitude = 0.5f * density * area * speed * speed +
                                  density * area * std::sqrt(g * size) * speed;
                // Never reverse the motion within one tick.
                magnitude = std::min(magnitude, 0.5f * body->massProperties.mass * speed / seconds);
                drag = -relative / speed * magnitude;
                simulation_.applyForce(handle, drag, centre);
            }

            // Spin drag as a couple of two opposite forces.
            const float spin = glm::length(body->angularVelocity);
            if (spin > 1.0e-3f && seconds > 0.0f) {
                const glm::vec3 axis = body->angularVelocity / spin;
                const float size = std::cbrt(accum.submerged);
                // Quadratic plus linear (wave-making) spin drag.
                float torque = 0.25f * density * std::pow(size, 5.0f) * spin * spin +
                               0.5f * density * std::pow(size, 5.0f) * std::sqrt(g / size) * spin;
                const float trace = body->inverseInertiaLocal[0][0] + body->inverseInertiaLocal[1][1] + body->inverseInertiaLocal[2][2];
                if (trace > 0.0f) torque = std::min(torque, 0.5f * spin * (3.0f / trace) / seconds);
                const glm::vec3 helper = std::abs(axis.y) < 0.9f ? glm::vec3{0.0f, 1.0f, 0.0f} : glm::vec3{1.0f, 0.0f, 0.0f};
                const glm::vec3 d = glm::normalize(glm::cross(axis, helper));
                const glm::vec3 force = glm::cross(-axis * torque, d) * 0.5f;
                simulation_.applyForce(handle, force, centre + d);
                simulation_.applyForce(handle, -force, centre - d);
            }

            // A body going into the water fast throws some of what it displaces up
            // as a crown of spray.
            const auto was = submergedPrev_.find(handle);
            const float before = was != submergedPrev_.end() ? was->second : 0.0f;
            if (accum.submerged > before + 1.0e-5f) splash(water, *body, accum.submerged - before, centre, accum.volume);
            submergedNow_[handle] = accum.submerged;

            floating_.push_back({.body = handle, .water = &water, .submergedVolume = accum.submerged,
                                 .submergedFraction = accum.volume > 0.0f ? accum.submerged / accum.volume : 0.0f,
                                 .centre = centre, .buoyancy = buoyancy, .drag = drag});
        }
    }

    void WaterSystem::setSurface(const render::MeshId mesh, const std::optional<render::MaterialId> material) {
        mesh_ = mesh;
        material_ = material;
        for (WaterBodyInstance *water : waters_) water->setSurfaceMesh(mesh_, material_);
    }

    void WaterSystem::update() {
        if (mesh_.value == 0) return;
        const std::optional<glm::vec3> viewer = focus_ ? focus_() : std::nullopt;
        for (WaterBodyInstance *water : waters_)
            water->updateSurface(viewer.value_or(water->position()));
    }

    std::vector<WaterBodyInstance::Plane> WaterSystem::regions() const {
        std::vector<WaterBodyInstance::Plane> out;
        for (const WaterBodyInstance *water : waters_) {
            WaterBodyInstance::Plane plane;
            if (out.size() < 4 && water->plane(plane)) out.push_back(plane);
        }
        return out;
    }

    void WaterSystem::absorb(const glm::vec3 position, const std::uint64_t units) {
        // The body whose surface the liquid went under (the lowest rest
        // level first would be wrong for stacked bodies; the first that
        // covers the point is the one the solver was told of).
        for (WaterBodyInstance *water : waters_)
            if (water->take(position.x, position.z, units)) return;
    }
}
