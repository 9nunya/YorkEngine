#include "engine/fluid/fluid_system.hxx"

#include <algorithm>
#include <cmath>
#include <thread>

#include "engine/fluid/fluid_instance.hxx"
#include "engine/physics/detail/workers.hxx"
#include "engine/physics/instances/physical_instance.hxx"
#include "engine/render/landscape_instances.hxx"

namespace york::engine {
    FluidSystem::FluidSystem(World &world, physics::Simulation &simulation, unsigned threads)
        : world_{world}, simulation_{simulation} {
        if (threads == 0) threads = std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
        workers_ = std::make_unique<physics::detail::Workers>(std::clamp(threads, 1u, 64u));
        added_ = world_.DescendantAdded.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) track(*descendant);
        });
        removing_ = world_.DescendantRemoving.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) untrack(*descendant);
        });
        for (Instance *descendant : world_.descendants()) track(*descendant);
        ticked_ = simulation_.PostSimulation.connect([this](const float dt) {
            if (fluids_.empty()) return;
            banked_ += dt;
            const float stepTime = 1.0f / kStepRate;
            if (banked_ + 1e-6f < stepTime) return;
            // At most a few steps' worth at once: a long stall is dropped,
            // not replayed in a burst.
            const float seconds = std::min(banked_, stepTime * 4.0f);
            banked_ = 0.0f;
            step(seconds);
        });
    }

    FluidSystem::~FluidSystem() {
        added_.disconnect();
        removing_.disconnect();
        ticked_.disconnect();
    }

    void FluidSystem::track(Instance &instance) {
        if (auto *fluid = dynamic_cast<FluidInstance *>(&instance)) {
            if (std::ranges::find(fluids_, fluid) == fluids_.end()) fluids_.push_back(fluid);
        } else if (auto *terrain = dynamic_cast<TerrainInstance *>(&instance)) {
            if (std::ranges::find(terrains_, terrain) == terrains_.end()) terrains_.push_back(terrain);
        }
    }

    void FluidSystem::untrack(Instance &instance) {
        // A part going away takes the stains lying on it (once its body is
        // gone, at the next step).
        if (dynamic_cast<PhysicalInstance *>(&instance) != nullptr) partsRemoved_ = true;
        std::erase(fluids_, dynamic_cast<FluidInstance *>(&instance));
        std::erase(terrains_, dynamic_cast<TerrainInstance *>(&instance));
    }

    void FluidSystem::step(const float seconds) {
        if (seconds <= 0.0f) return;
        if (partsRemoved_) {
            partsRemoved_ = false;
            for (FluidInstance *fluid : fluids_) {
                std::vector<std::uint64_t> gone;
                for (const fluid::Stain &stain : fluid->stains().stains())
                    if (stain.body != 0 && std::ranges::find(gone, stain.body) == gone.end()
                        && [&] {
                               const PhysicalInstance *part = simulation_.instance(physics::BodyHandle{stain.body});
                               return part == nullptr || part->isDestroyed();
                           }())
                        gone.push_back(stain.body);
                for (const std::uint64_t body : gone) fluid->stains().removeBody(body);
            }
        }
        for (FluidInstance *fluid : fluids_) {
            if (!fluid->enabled()) continue;
            if (fluid->particleCount() > 0) stepFluid(*fluid, seconds);
            fluid->stains().step(seconds);
        }
    }

    void FluidSystem::stepFluid(FluidInstance &fluid, const float seconds) {
        fluid::FluidSolver &solver = fluid.solver();
        const auto positions = solver.positions();
        // The region the liquid can reach this step: its bounds, grown by how
        // far its fastest particle can go and a particle's size.
        glm::vec3 low{positions.front()}, high{positions.front()};
        float fastest = 0.0f;
        const auto velocities = solver.velocities();
        for (std::size_t i = 0; i < positions.size(); ++i) {
            low = glm::min(low, positions[i]);
            high = glm::max(high, positions[i]);
            fastest = std::max(fastest, glm::dot(velocities[i], velocities[i]));
        }
        const float grow = solver.settings().particleRadius * 2.0f + std::sqrt(fastest) * seconds + 0.05f;
        low -= glm::vec3{grow};
        high += glm::vec3{grow};
        const physics::ColliderProbe probe = simulation_.probeRegion(low, high);

        std::vector<const TerrainInstance *> terrains;
        for (const TerrainInstance *terrain : terrains_)
            if (!terrain->isDestroyed()) {
                // Generated here, on one thread: the solver reads it from several.
                (void)terrain->heights();
                terrains.push_back(terrain);
            }

        solver.setGravity(simulation_.gravity());
        solver.setCollisionQuery([&probe, &terrains](const glm::vec3 center, const float radius)
                                     -> std::optional<fluid::SurfaceHit> {
            std::optional<fluid::SurfaceHit> best;
            if (const auto contact = probe.deepest(center, radius))
                best = fluid::SurfaceHit{contact->normal, contact->depth, contact->velocity, contact->body.value,
                                         !contact->moving};
            for (const TerrainInstance *terrain : terrains) {
                // The ground as the plane under the particle: close enough at
                // a drop's scale, and as cheap as one height lookup.
                const float ground = terrain->heightAt(center.x, center.z);
                if (center.y - radius > ground + 0.5f) continue;
                const glm::vec3 normal = terrain->normalAt(center.x, center.z);
                const float depth = radius - (center.y - ground) * normal.y;
                if (depth > 0.0f && (!best || depth > best->depth))
                    best = fluid::SurfaceHit{normal, depth, glm::vec3{0.0f}, 0, true};
            }
            return best;
        });
        physics::detail::Workers *workers = workers_.get();
        if (workers->count() > 1)
            solver.setParallel([workers](const std::size_t count, const std::function<void(std::size_t, std::size_t)> &work) {
                workers->parallelFor(count, work);
            });
        solver.step(seconds);
        // The probe and terrain list are this step's; never call back into them.
        solver.setCollisionQuery(nullptr);
        solver.setParallel(nullptr);
        fluid.recordImpacts(solver.impacts());
        // What reached something fixed lies on it from now on.
        const float volume = fluid.particleVolume();
        for (const fluid::Deposit &deposit : solver.deposits())
            fluid.stains().deposit(deposit.position, deposit.normal, deposit.velocity, volume, deposit.body);
    }

    void FluidSystem::build(std::vector<render::InstanceBatch> &batches, std::vector<render::FluidDraw> &draws) {
        const auto visible = [](const FluidInstance *fluid) {
            return fluid->enabled() && !fluid->isDestroyed() && (fluid->particleCount() > 0 || fluid->stains().size() > 0);
        };
        std::size_t drawn = 0;
        for (const FluidInstance *fluid : fluids_)
            if (visible(fluid)) ++drawn;
        // Sized before any is filled, so the spans handed out stay valid.
        transforms_.resize(drawn);
        particles_.resize(drawn);
        stains_.resize(drawn);
        std::size_t slot = 0;
        for (const FluidInstance *fluid : fluids_) {
            if (!visible(fluid)) continue;
            const fluid::FluidSolver &solver = fluid->solver();
            const auto positions = solver.positions();
            const auto velocities = solver.velocities();
            std::vector<render::FluidParticle> &particles = particles_[slot];
            std::vector<render::FluidStain> &stains = stains_[slot];
            std::vector<glm::mat4> &list = transforms_[slot++];
            particles.resize(positions.size());
            const float size = solver.settings().particleRadius * fluid->renderScale();
            const float stretch = fluid->stretch();
            for (std::size_t i = 0; i < positions.size(); ++i)
                particles[i] = render::FluidParticle{glm::vec4{positions[i], size}, glm::vec4{velocities[i], 0.0f}};

            const fluid::StainField &field = fluid->stains();
            const auto lying = field.stains();
            stains.resize(lying.size());
            for (std::size_t i = 0; i < lying.size(); ++i) {
                const fluid::Stain &stain = lying[i];
                stains[i] = render::FluidStain{
                    glm::vec4{stain.position, stain.radius},
                    glm::vec4{stain.normal, field.thickness(stain)},
                    glm::vec4{stain.along, stain.elongation},
                    glm::vec4{static_cast<float>(stain.seed & 0xFFFFFFu) / static_cast<float>(0xFFFFFF),
                              field.dryness(stain), stain.runLength, stain.splash},
                };
            }

            render::FluidDraw draw;
            draw.particles = particles;
            draw.stains = stains;
            draw.absorption = fluid->absorption();
            draw.opacity = fluid->opacity();
            draw.albedo = fluid->albedo();
            draw.roughness = fluid->roughness();
            draw.scattering = fluid->scattering();
            draw.reflectance = fluid->reflectance();
            draw.refraction = fluid->refraction();
            draw.smoothing = fluid->smoothing();
            draw.stretch = stretch;
            draw.maxStretch = fluid->stretchLimit();
            draw.driedColor = fluid->driedColor();
            draw.wetting = fluid->wetting();
            draw.iridescence = fluid->iridescence();
            draws.push_back(draw);
            // The drops' shadows (the surface itself is the fluid
            // renderer's), only when asked for: a shadow draw per drop is
            // dear for a shadow the size of a drop.
            if (!dropMesh_ || !fluid->castShadows() || positions.empty()) {
                list.clear();
                continue;
            }
            list.resize(positions.size());
            for (std::size_t i = 0; i < positions.size(); ++i) {
                const glm::vec3 v = velocities[i];
                const float speed = glm::length(v);
                // A moving drop is drawn as a streak along its motion, thinned
                // to keep about its volume; a resting one is round.
                const float along = std::min(size + speed * stretch * 0.5f, size * fluid->stretchLimit());
                const float across = size * std::sqrt(size / along);
                glm::vec3 a = speed > 1e-4f ? v / speed : glm::vec3{0.0f, 1.0f, 0.0f};
                const glm::vec3 helper = std::abs(a.y) < 0.9f ? glm::vec3{0.0f, 1.0f, 0.0f} : glm::vec3{1.0f, 0.0f, 0.0f};
                const glm::vec3 b = glm::normalize(glm::cross(helper, a));
                const glm::vec3 c = glm::cross(a, b);
                // The ball mesh has radius 0.5: scale by the diameter.
                glm::mat4 m{1.0f};
                m[0] = glm::vec4{b * (across * 2.0f), 0.0f};
                m[1] = glm::vec4{a * (along * 2.0f), 0.0f};
                m[2] = glm::vec4{c * (across * 2.0f), 0.0f};
                m[3] = glm::vec4{positions[i], 1.0f};
                list[i] = m;
            }
            render::InstanceBatch batch;
            batch.mesh = *dropMesh_;
            batch.transforms = list;
            batch.color = glm::vec4{fluid->color(), 1.0f};
            batch.materialOverride = fluid->materialOverride();
            // Drops shade only what is close: their shadows are noise-scale.
            batch.castsShadows = true;
            batch.shadowCascades = 0x1u;
            batch.shadowOnly = true;
            batches.push_back(batch);
        }
    }
}
