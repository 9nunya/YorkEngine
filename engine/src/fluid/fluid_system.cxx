#include "engine/fluid/fluid_system.hxx"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <map>
#include <numbers>
#include <tuple>
#include <type_traits>
#include <variant>

#include <glm/gtx/quaternion.hpp>
#include <utility>

#include "compute/context.hxx"
#include "engine/fluid/fluid_instance.hxx"
#include "engine/physics/instances/physical_instance.hxx"
#include "engine/render/base_part.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "render/device.hxx"

namespace york::engine {
    namespace {
        constexpr uint32_t kSlots = ::york::fluid::MpmSolver::kMaxMaterials;
        // Frames a freed slot waits, so the clear of its last liquid is
        // applied before another Fluid's liquid takes the id.
        constexpr int kDrainFrames = 4;
        // The drawn radius of a particle with radiusScale 1: the radius of a
        // ball of its volume.
        const float kNaturalRadius =
            std::cbrt(3.0f * FluidInstance::kParticleVolume / (4.0f * std::numbers::pi_v<float>));
        // Merged impacts: one per collider and cell this wide.
        constexpr float kImpactCell = 0.04f;
        // Volume (m^3) that stains a MeshPart fully at the point it lands.
        constexpr float kFullStainVolume = 2.0e-6f;
        // Room left for the terrain's plane under the solids.
        constexpr std::size_t kMaxBodyColliders = 127;
        // Of those, kept for what stands still, however many bodies are about:
        // liquid that loses the floor under it falls out of the world.
        constexpr std::size_t kFixedColliders = 64;
        // How far under everything solid liquid is given up (m).
        constexpr float kUnderWorld = 1.0f;
        // Smears are merged on a finer grid than impacts: a trail is a string
        // of them.
        constexpr float kSmearCell = 0.01f;
        // The film that fully covers a stain (m): a smear's volume over its
        // area, against this, is how strongly it stains.
        constexpr float kOpaqueFilm = 2.0e-4f;
        // A bone hull faster than this moved by a pose jump, not by moving.
        constexpr float kMaxSkinSpeed = 40.0f;

        // What a liquid leaves on a MeshPart and how it dries (MeshPart::stain):
        // a clear liquid only darkens and leaves a faint mark that goes as it
        // dries; a liquid that leaves solids (blood) stays and clots.
        struct StainLook {
            glm::vec3 color{0.0f};
            float strength{1.0f};
            float residue{1.0f};
            float clot{0.0f};
            float dryRate{0.09f}; // wetness per second
        };
        StainLook stainLookOf(const FluidMaterialInstance &material) {
            StainLook look;
            look.color = material.stainColor();
            const bool clear = material.opacity() <= 0.5f && material.scattering() <= 50.0f;
            look.strength = clear ? 0.25f : 1.0f;
            const auto &settings = material.wallRunSettings();
            look.residue = std::clamp(settings.residue, 0.0f, 1.0f);
            // How much darker it is dried than wet.
            const auto luma = [](const glm::vec3 &c) { return glm::dot(c, glm::vec3{0.2126f, 0.7152f, 0.0722f}); };
            look.clot = look.residue > 0.0f
                            ? std::clamp(1.0f - luma(material.driedColor()) / std::max(luma(look.color), 1.0e-3f), 0.0f, 1.0f)
                            : 0.0f;
            // Never dries when its drying time is none (oil, honey): the
            // slowest rate a texel can have.
            look.dryRate = settings.dryTime > 0.0f ? std::clamp(1.0f / settings.dryTime, 0.0004f, 0.1f) : 0.0004f;
            return look;
        }
        // Metres round the layer's wet area its ground is gathered over (how
        // far a pool can run before the next gathering).
        constexpr float kGroundMargin = 1.0f;
        // A layer volume below this (m^3) counts as none (a slot is freed).
        constexpr double kNoVolume = 1.0e-10;

        // How readily a part's surface drinks liquid (0..1 of the layer's
        // soak rate): bare earth, grass, fabric and wood do, stone a little,
        // metal, glass and plastic not at all.
        float porosityOf(const std::string_view material) {
            constexpr std::pair<std::string_view, float> kPorous[]{
                {"Sand", 0.8f},  {"Grass", 0.7f}, {"Fabric", 0.6f},  {"Wood", 0.3f},
                {"Brick", 0.25f}, {"Leather", 0.2f}, {"Concrete", 0.15f}, {"Cobblestone", 0.1f},
                {"Asphalt", 0.05f}, {"Rock", 0.05f}, {"Slate", 0.03f},
            };
            for (const auto &[name, porosity] : kPorous)
                if (material == name) return porosity;
            return 0.0f;
        }
    }

    FluidSystem::FluidSystem(World &world, physics::Simulation &simulation)
        : world_{world}, simulation_{simulation} {
        added_ = world_.DescendantAdded.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) track(*descendant);
        });
        removing_ = world_.DescendantRemoving.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) untrack(*descendant);
        });
        for (Instance *descendant : world_.descendants()) track(*descendant);
        ticked_ = simulation_.PostSimulation.connect([this](const float dt) {
            simTime_ += dt;
            if (fluids_.empty() && pendingClear_ == 0) return;
            banked_ = std::min(banked_ + dt, ::york::fluid::LiquidWorld::kMaxStep * 4.0f);
            if (!rendered()) stepStandalone();
        });
    }

    FluidSystem::~FluidSystem() {
        added_.disconnect();
        removing_.disconnect();
        ticked_.disconnect();
        // The solver's buffers before the context and device they live on.
        liquid_.reset();
        context_.reset();
        device_.reset();
    }

    void FluidSystem::setRenderer(StepNow stepNow) { stepNow_ = std::move(stepNow); }

    void FluidSystem::track(Instance &instance) {
        if (auto *fluid = dynamic_cast<FluidInstance *>(&instance)) {
            if (std::ranges::find(fluids_, fluid) == fluids_.end()) fluids_.push_back(fluid);
        } else if (auto *terrain = dynamic_cast<TerrainInstance *>(&instance)) {
            if (std::ranges::find(terrains_, terrain) == terrains_.end()) terrains_.push_back(terrain);
        } else if (auto *mesh = dynamic_cast<MeshPartInstance *>(&instance)) {
            if (std::ranges::find(meshes_, mesh) == meshes_.end()) meshes_.push_back(mesh);
        }
    }

    void FluidSystem::untrack(Instance &instance) {
        // A part going away takes the stains lying on it.
        if (dynamic_cast<PhysicalInstance *>(&instance) != nullptr) partsRemoved_ = true;
        if (auto *mesh = dynamic_cast<MeshPartInstance *>(&instance)) {
            std::erase(meshes_, mesh);
            for (FluidInstance *fluid : fluids_) fluid->skinRuns().remove(mesh);
            std::erase_if(poses_, [&](const auto &entry) { return entry.first.first == mesh; });
        }
        if (auto *fluid = dynamic_cast<FluidInstance *>(&instance)) {
            std::erase(fluids_, fluid);
            for (uint32_t slot = 0; slot < kSlots; ++slot)
                if (slots_[slot] == fluid) {
                    // Its liquid goes with it.
                    slots_[slot] = nullptr;
                    pendingClear_ |= 1u << slot;
                    draining_[slot] = kDrainFrames;
                }
            for (Sent &sent : sent_)
                for (FluidInstance *&owner : sent.slots)
                    if (owner == fluid) owner = nullptr;
        }
        std::erase(terrains_, dynamic_cast<TerrainInstance *>(&instance));
        if (&instance == terrainSource_) {
            terrainSource_ = nullptr;
            terrainHeights_.reset();
        }
    }

    double FluidSystem::pendingDrains() const noexcept {
        double total = 0.0;
        for (const ::york::fluid::SurfaceDeposit &d : drains_) total += d.volume;
        return total;
    }

    std::optional<uint32_t> FluidSystem::slotOf(const FluidInstance &fluid) const {
        for (uint32_t slot = 0; slot < kSlots; ++slot)
            if (slots_[slot] == &fluid) return slot;
        return std::nullopt;
    }

    std::optional<uint32_t> FluidSystem::claimSlot(FluidInstance &fluid) {
        if (const auto held = slotOf(fluid)) return held;
        for (uint32_t i = 0; i < kSlots; ++i)
            if (slots_[i] == nullptr && draining_[i] == 0 && !layerHolds_[i]) {
                slots_[i] = &fluid;
                return i;
            }
        return std::nullopt;
    }

    void FluidSystem::stepThreads(const float seconds) {
        for (int &frames : justDrained_) frames = std::max(frames - 1, 0);
        if (!(seconds > 0.0f)) return;
        const std::optional<::york::fluid::GroundTerrain> terrain = groundTerrain();
        // The skins a thread can meet, posed once.
        struct Skin {
            MeshPartInstance *mesh{};
            struct Bone {
                PFrame frame;
                const MeshPartInstance::BoneHull *hull{};
            };
            std::vector<Bone> bones;
            glm::vec3 centre{0.0f};
            float radius{0.0f};
        };
        std::vector<Skin> skins;
        bool posed = false;
        const auto pose = [&] {
            posed = true;
            for (MeshPartInstance *mesh : meshes_) {
                if (mesh->isDestroyed() || !mesh->skinned() || !mesh->visible() || mesh->stainResolution() == 0 ||
                    mesh->wornOn() != nullptr) continue;
                Skin skin{mesh, {}, glm::vec3{0.0f}, 0.0f};
                for (const MeshPartInstance::BoneHull &hull : mesh->boneHulls())
                    skin.bones.push_back({mesh->jointWorldPFrame(hull.joint), &hull});
                if (skin.bones.empty()) continue;
                for (const Skin::Bone &bone : skin.bones) skin.centre += bone.frame.position / static_cast<float>(skin.bones.size());
                for (const Skin::Bone &bone : skin.bones)
                    skin.radius = std::max(skin.radius, glm::distance(skin.centre, bone.frame.position) + bone.hull->radius);
                skins.push_back(std::move(skin));
            }
        };
        std::vector<fluid::ThreadLanding> landings;
        for (std::size_t f = 0; f < fluids_.size(); ++f) {
            FluidInstance *fluid = fluids_[f];
            const FluidMaterialInstance *found = fluid->effectiveMaterial();
            const FluidMaterialInstance &material = found != nullptr ? *found : water_;
            const StainLook look = stainLookOf(material);
            fluid->marks().step(seconds, material.wallRunSettings().dryTime, material.wallRunSettings().residue > 0.05f && fluid->stainsEnabled());
            if (!fluid->threadsBusy()) continue;
            fluid->pourThreads(seconds, simulation_.gravity());
            fluid->skinRuns().step(seconds, simulation_.gravity(),
                {look.color, look.residue, look.clot, look.dryRate},
                [fluid](const glm::vec3 position, const glm::vec3 velocity, const float volume, const float tail) {
                    fluid->threads().drop(position, velocity, volume, tail);
                });
            if (fluid->threads().empty()) continue;
            if (!posed) pose();
            struct Struck {
                const Skin *skin{};
                uint32_t joint{0};
                physics::BodyHandle body{};
                TerrainInstance *terrain{};
            };
            std::vector<Struck> struck;
            landings.clear();
            fluid->threads().step(seconds, simulation_.gravity(), [&](const glm::vec3 from, const glm::vec3 to) -> std::optional<fluid::ThreadHit> {
                const glm::vec3 way = to - from;
                const float length = glm::length(way);
                if (!(length > 1.0e-6f)) return std::nullopt;
                std::optional<fluid::ThreadHit> best;
                const auto take = [&](const float share, const glm::vec3 normal, const Struck &what) {
                    if (best && best->share <= share) return;
                    best = fluid::ThreadHit{share, from + way * share, normal, struck.size(), what.skin != nullptr};
                    struck.push_back(what);
                };
                physics::QueryFilter filter;
                filter.includeSensors = false;
                // Past what liquid does not meet: a rig's bone shapes stand aside
                // for the skin drawn over them.
                for (int tries = 0; tries < 4; ++tries) {
                    const auto hit = simulation_.rayCast(from, way / length, length, filter);
                    if (!hit) break;
                    const PhysicalInstance *part = simulation_.instance(hit->body);
                    if (part == nullptr || part->fluidCollide()) {
                        take(hit->distance / length, hit->normal, {nullptr, 0, hit->body, nullptr});
                        break;
                    }
                    if (part->collisionGroup() != 0) filter.ignoreGroup = part->collisionGroup();
                    else filter.ignore = hit->body;
                }
                for (TerrainInstance *ground : terrains_) {
                    const float half = ground->size() * 0.5f;
                    if (ground->isDestroyed() || std::abs(to.x) > half || std::abs(to.z) > half) continue;
                    const float height = ground->heightAt(to.x, to.z);
                    if (to.y > height) continue;
                    const float above = from.y - ground->heightAt(from.x, from.z);
                    take(above > 0.0f ? above / std::max(above + height - to.y, 1.0e-6f) : 0.0f, ground->normalAt(to.x, to.z), {nullptr, 0, {}, ground});
                }
                for (const Skin &skin : skins) {
                    if (glm::distance(skin.centre, from) > skin.radius + length) continue;
                    for (const Skin::Bone &bone : skin.bones) {
                        if (glm::distance(bone.frame.position, from) > bone.hull->radius + length) continue;
                        const glm::quat back = glm::conjugate(bone.frame.rotation);
                        const glm::vec3 a = back * (from - bone.frame.position), d = back * way;
                        float enter = 0.0f, leave = 1.0f;
                        glm::vec3 facing{0.0f};
                        bool inside = true;
                        for (const glm::vec4 &plane : bone.hull->planes) {
                            const float off = glm::dot(glm::vec3{plane}, a) - plane.w, rate = glm::dot(glm::vec3{plane}, d);
                            if (off > 0.0f) inside = false;
                            if (std::abs(rate) < 1.0e-9f) {
                                if (off > 0.0f) { leave = -1.0f; break; }
                                continue;
                            }
                            const float t = -off / rate;
                            if (rate < 0.0f) { if (t > enter) enter = t, facing = glm::vec3{plane}; }
                            else leave = std::min(leave, t);
                            if (enter > leave) break;
                        }
                        // One that starts inside is on its way out of a wound.
                        if (inside || enter > leave || facing == glm::vec3{0.0f}) continue;
                        take(enter, bone.frame.rotation * facing, {&skin, bone.hull->joint, {}, nullptr});
                    }
                }
                return best;
            }, landings);
            std::vector<FluidImpact> impacts;
            for (const fluid::ThreadLanding &landing : landings) {
                const Struck &what = struck[landing.hit.what];
                const glm::vec3 normal = landing.hit.normal;
                FluidImpact impact;
                impact.position = landing.hit.position;
                impact.normal = normal;
                impact.speed = std::max(-glm::dot(landing.velocity, normal), 0.0f);
                impact.volume = landing.volume;
                if (what.skin != nullptr) {
                    MeshPartInstance *mesh = what.skin->mesh;
                    impact.hit = mesh;
                    if (fluid->stainsEnabled()) {
                        mesh->prepareSkinPoints();
                        if (const auto at = mesh->skinPointNear(what.joint, landing.hit.position, 0.04f)) {
                            const float drop = std::cbrt(3.0f * landing.volume / (4.0f * std::numbers::pi_v<float>));
                            mesh->stainAt(*at, std::clamp(drop * 3.0f, 0.004f, 0.02f), look.color, look.strength, 1.0f, look.residue, look.clot, look.dryRate);
                            fluid->skinRuns().land(*mesh, *at, landing.volume);
                        }
                    }
                } else {
                    PhysicalInstance *part = simulation_.instance(what.body);
                    if (what.terrain != nullptr) impact.hit = what.terrain;
                    else if (part != nullptr && !part->isDestroyed()) impact.hit = part;
                    auto *mesh = dynamic_cast<MeshPartInstance *>(impact.hit);
                    if (mesh != nullptr && mesh->stainResolution() > 0) {
                        if (fluid->stainsEnabled())
                            mesh->stain(impact.position, std::clamp(std::cbrt(landing.volume) * 2.0f, 0.004f, 0.03f), look.color, look.strength, 1.0f,
                                        look.residue, look.clot, look.dryRate);
                    } else if (const auto slot = claimSlot(*fluid)) {
                        const std::uint64_t body = part != nullptr ? what.body.value : 0;
                        if (normal.y >= fluid::WallRuns::kWallNormal) {
                            fluid->marks().add(impact.position, normal, landing.velocity, landing.volume);
                            drains_.push_back(::york::fluid::SurfaceDeposit{impact.position + normal * 0.01f, landing.volume, *slot});
                            justDrained_[*slot] = 12;
                        } else if (std::abs(normal.y) < fluid::WallRuns::kWallNormal) {
                            const std::optional<float> floor = ::york::fluid::SurfaceLayer::bedBelow(ground_, terrain ? &*terrain : nullptr,
                                                                                                     impact.position + normal * 0.02f);
                            fluid->wallRuns().setSettings(material.wallRunSettings());
                            fluid->wallRuns().deposit(impact.position, normal, landing.velocity, landing.volume, body,
                                                      floor ? std::max(impact.position.y - *floor, 0.0f) : std::numeric_limits<float>::infinity());
                        }
                    }
                }
                if (impacts.size() < kMaxEventsPerReport) impacts.push_back(impact);
            }
            for (const FluidImpact &impact : impacts) {
                fluid->Impacted.fire(impact);
                // A handler may have removed the Fluid.
                if (std::ranges::find(fluids_, fluid) == fluids_.end()) break;
            }
        }
    }

    bool FluidSystem::hasLiquid() const {
        if (pendingClear_ != 0 || surfaceBusy_ || !drains_.empty()) return true;
        for (FluidInstance *fluid : fluids_)
            if (fluid->particleCount() > 0 || fluid->sprayCount() > 0 || !fluid->streams().empty() ||
                (fluid->clearPending() && slotOf(*fluid)))
                return true;
        return false;
    }

    void FluidSystem::ensureGpu() {
        if (liquid_ || gpuFailed_) return;
        try {
            device_ = std::make_unique<render::Device>();
            device_->initialize();
            context_ = std::make_unique<compute::Context>(*device_);
            liquid_ = std::make_unique<::york::fluid::LiquidWorld>(*context_);
        } catch (const std::exception &error) {
            // No GPU (or no Vulkan): liquid is accepted and not simulated.
            std::cerr << "[fluid] no GPU for the liquid solver; liquid will not be simulated: " << error.what()
                      << '\n';
            liquid_.reset();
            context_.reset();
            device_.reset();
            gpuFailed_ = true;
        }
    }

    void FluidSystem::stepStandalone() {
        if (rendered() || banked_ + 1.0e-6f < 1.0f / kStandaloneRate) return;
        if (!hasLiquid()) {
            banked_ = 0.0f;
            return;
        }
        ensureGpu();
        const ::york::fluid::LiquidFrame frame = buildFrame();
        if (!liquid_) return;
        try {
            liquid_->step(frame);
            for (::york::fluid::LiquidResult &result : liquid_->takeResults()) inbox_.push_back(std::move(result));
        } catch (const std::exception &error) {
            std::cerr << "[fluid] the liquid solver failed; liquid stops: " << error.what() << '\n';
            liquid_.reset();
            context_.reset();
            device_.reset();
            gpuFailed_ = true;
        }
    }

    std::optional<::york::fluid::LiquidFrame> FluidSystem::takeFrame() {
        untaken_ = 0;
        if (!hasLiquid()) {
            banked_ = 0.0f;
            return std::nullopt;
        }
        return buildFrame();
    }

    void FluidSystem::deliver(std::vector<::york::fluid::LiquidResult> results) {
        for (::york::fluid::LiquidResult &result : results) inbox_.push_back(std::move(result));
    }

    ::york::fluid::LiquidFrame FluidSystem::buildFrame() {
        ::york::fluid::LiquidFrame frame;
        frame.sequence = ++sequence_;
        frame.dt = std::min(banked_, ::york::fluid::LiquidWorld::kMaxStep);
        banked_ = 0.0f;
        frame.gravity = simulation_.gravity();
        frame.clearMask = pendingClear_;
        pendingClear_ = 0;

        Sent sent;
        sent.sequence = frame.sequence;
        bool any = false;
        glm::vec3 low{0.0f}, high{0.0f};
        const auto take = [&](const glm::vec3 a, const glm::vec3 b) {
            low = any ? glm::min(low, a) : a;
            high = any ? glm::max(high, b) : b;
            any = true;
        };

        for (FluidInstance *fluid : fluids_) {
            std::optional<uint32_t> slot = slotOf(*fluid);
            const bool cleared = fluid->takeCleared();
            if (slot && cleared) frame.clearMask |= 1u << *slot;
            std::vector<FluidInstance::Pending> emitted = fluid->takeEmitted();
            std::vector<FluidInstance::SprayPending> spray = fluid->takeSpray();
            auto &streams = fluid->streams();
            if (!slot && (!emitted.empty() || !spray.empty() || !streams.empty())) {
                slot = claimSlot(*fluid);
                if (!slot) {
                    if (!slotsWarned_)
                        std::cerr << "[fluid] more than " << kSlots
                                  << " Fluids hold liquid at once; the rest are not simulated\n";
                    slotsWarned_ = true;
                    fluid->setReportedCount(0, 0);
                    streams.clear();
                    continue;
                }
            }
            if (!slot) continue;
            const float lifetime = fluid->lifetime();
            int added = 0;
            for (const FluidInstance::Pending &particle : emitted) {
                frame.emits.push_back(::york::fluid::EmitParticle{particle.position, *slot, particle.velocity, lifetime});
                ++added;
            }
            for (const FluidInstance::SprayPending &drop : spray)
                frame.spray.push_back(::york::fluid::SprayDrop{drop.position, drop.diameter, drop.velocity, *slot,
                                                               drop.group});
            sent.sprayEmitted[*slot] = static_cast<int>(spray.size());
            if (fluid->sprayBreakup()) frame.sprayMask |= 1u << *slot;
            // Streams lay a layer each kSpacing of travel. A layer due tau
            // seconds into the step goes in at origin - v tau: after the
            // step it is where a layer leaving at tau would be.
            for (FluidInstance::Stream &stream : streams) {
                const float speed = glm::length(stream.velocity);
                const float span = std::min(frame.dt, stream.remaining);
                stream.remaining -= frame.dt;
                if (span <= 0.0f || speed <= 0.0f) continue;
                const float every = FluidInstance::kSpacing / speed;
                for (float tau = (FluidInstance::kSpacing - stream.travelled) / speed; tau <= span + 1.0e-7f;
                     tau += every) {
                    if (fluid->room() < static_cast<int>(stream.layer.size())) break;
                    const glm::vec3 at = stream.origin - stream.velocity * std::max(tau, 0.0f);
                    for (const glm::vec3 &offset : stream.layer)
                        frame.emits.push_back(::york::fluid::EmitParticle{at + offset, *slot, stream.velocity, lifetime});
                    fluid->addStreamed(static_cast<int>(stream.layer.size()));
                    added += static_cast<int>(stream.layer.size());
                }
                stream.travelled = std::fmod(stream.travelled + speed * span, FluidInstance::kSpacing);
            }
            std::erase_if(streams, [](const FluidInstance::Stream &s) { return s.remaining <= 0.0f; });
            sent.emitted[*slot] = added;
        }
        for (const ::york::fluid::EmitParticle &particle : frame.emits) {
            const glm::vec3 reach = glm::abs(particle.velocity) * ::york::fluid::LiquidWorld::kMaxStep + glm::vec3{0.05f};
            take(particle.position - reach, particle.position + reach);
        }
        for (const ::york::fluid::SprayDrop &drop : frame.spray) {
            const glm::vec3 reach = glm::abs(drop.velocity) * ::york::fluid::LiquidWorld::kMaxStep + glm::vec3{0.05f};
            take(drop.position - reach, drop.position + reach);
        }
        sent.emits = any;
        sent.emitLow = low;
        sent.emitHigh = high;
        // Emits of frames whose report is not back yet: the report the solids
        // are gathered round knows nothing of them (a new wound far from the
        // liquid would fall through the floor until it did).
        {
            const float g = glm::length(frame.gravity);
            const float t = ::york::fluid::LiquidWorld::kMaxStep * 2.0f;
            for (const Sent &earlier : sent_)
                if (earlier.emits) {
                    const glm::vec3 fall{0.0f, 0.5f * g * t * t, 0.0f};
                    take(earlier.emitLow - fall, earlier.emitHigh);
                }
        }

        // The material table: every slot up to the highest in use.
        uint32_t used = 0;
        for (uint32_t i = 0; i < kSlots; ++i)
            if (slots_[i] != nullptr || draining_[i] > 0) used = i + 1;
        frame.materials.reserve(used);
        for (uint32_t i = 0; i < used; ++i) {
            const FluidMaterialInstance *material = slots_[i] != nullptr ? slots_[i]->effectiveMaterial() : nullptr;
            frame.materials.push_back((material != nullptr ? *material : water_).solverMaterial());
        }
        // Every liquid hands its settled films over (the surface layer, wall
        // runs, MeshPart stains): a film thinner than a particle cannot be
        // drawn as particles.
        for (uint32_t i = 0; i < kSlots; ++i)
            if (slots_[i] != nullptr) frame.absorbMask |= 1u << i;
        // The surface layer's table: every slot's look on the ground.
        frame.surface.materials.reserve(used);
        for (uint32_t i = 0; i < used; ++i) {
            const FluidMaterialInstance *material = slots_[i] != nullptr ? slots_[i]->effectiveMaterial() : nullptr;
            const bool stains = slots_[i] != nullptr && slots_[i]->stainsEnabled();
            frame.surface.materials.push_back((material != nullptr ? *material : water_).surfaceMaterial(stains));
        }
        if (frame.surface.materials.empty()) frame.surface.materials.push_back(water_.surfaceMaterial(false));
        frame.surface.deposits = std::exchange(drains_, {});
        if (focus_)
            if (const std::optional<glm::vec3> at = focus_()) frame.surface.focus = *at;
        // Water takes the liquids that are denser than it (oil floats).
        if (waterRegions_) {
            frame.waters = waterRegions_();
            for (uint32_t i = 0; i < kSlots; ++i) {
                const FluidMaterialInstance *material = slots_[i] != nullptr ? slots_[i]->effectiveMaterial() : nullptr;
                if (slots_[i] != nullptr && (material != nullptr ? *material : water_).density() >= 990.0f)
                    frame.waterMask |= 1u << i;
            }
        }
        sent.slots = slots_;
        for (int &left : draining_)
            if (left > 0) --left;

        // The solids round where the liquid is (the newest report's bounds,
        // grown by how far it can have gone since) and where it is going in.
        if (known_) {
            const float g = glm::length(frame.gravity);
            const float t = ::york::fluid::LiquidWorld::kMaxStep * 2.0f;
            const float grow = knownSpeed_ * t + 0.5f * g * t * t + 0.1f;
            take(known_->first - glm::vec3{grow}, known_->second + glm::vec3{grow});
        }
        if (any) gatherColliders(frame, sent, low, high);
        lastColliders_ = frame.colliders;
        // The ground under the liquid, the layer's pools and what drains into it.
        {
            bool reach = any;
            glm::vec3 lo = low, hi = high;
            const auto grow = [&](const glm::vec3 a, const glm::vec3 b) {
                lo = reach ? glm::min(lo, a) : a;
                hi = reach ? glm::max(hi, b) : b;
                reach = true;
            };
            if (lastSurface_ && lastSurface_->hasBounds)
                grow(lastSurface_->boundsMin - glm::vec3{kGroundMargin}, lastSurface_->boundsMax + glm::vec3{kGroundMargin});
            for (const ::york::fluid::SurfaceDeposit &d : frame.surface.deposits)
                grow(d.position - glm::vec3{kGroundMargin}, d.position + glm::vec3{kGroundMargin});
            if (reach) gatherGround(frame, lo - glm::vec3{0.0f, 2.0f, 0.0f}, hi);
            frame.surface.ground = ground_;
            frame.surface.groundVersion = groundVersion_;
            frame.surface.terrain = groundTerrain();
        }

        sent_.push_back(std::move(sent));
        // Reports come back within a few frames; one that never does (a
        // frame the renderer dropped) must not hold its entry for ever.
        while (sent_.size() > 16) sent_.pop_front();
        return frame;
    }

    void FluidSystem::gatherColliders(::york::fluid::LiquidFrame &frame, Sent &sent, const glm::vec3 low, const glm::vec3 high) {
        const glm::vec3 centre = (low + high) * 0.5f;
        // All the way down: what has nothing left under it is not coming back.
        const physics::ColliderProbe probe = simulation_.probeRegion({low.x, std::min(low.y, frame.killBelow), low.z}, high);
        float bottom = std::numeric_limits<float>::max();
        struct Candidate {
            float distance;
            ::york::fluid::Collider collider;
            Owner owner;
        };
        std::vector<Candidate> candidates;
        for (const physics::ColliderProbe::Entry &entry : probe.entries()) {
            // A rig's bone shapes stand aside for its skinned MeshParts' hulls.
            if (const PhysicalInstance *owner = simulation_.instance(entry.body); owner != nullptr && !owner->fluidCollide())
                continue;
            if (!entry.dynamic) bottom = std::min(bottom, entry.minimum.y);
            if (entry.maximum.y < low.y) continue;
            const PFrame pose = compose(entry.pose, entry.collider.localPose);
            ::york::fluid::Collider collider;
            collider.position = pose.position;
            collider.rotation = pose.rotation;
            bool usable = true;
            std::visit(
                [&]<typename Shape>(const Shape &shape) {
                    using namespace physics::Shapes;
                    if constexpr (std::is_same_v<Shape, Box>) {
                        // Box{length (x), width (z), height (y)}.
                        collider.shape = ::york::fluid::ColliderShape::Box;
                        collider.extents = glm::vec3{shape.length, shape.height, shape.width} * 0.5f;
                    } else if constexpr (std::is_same_v<Shape, Sphere>) {
                        collider.shape = ::york::fluid::ColliderShape::Sphere;
                        collider.extents = glm::vec3{shape.radius, 0.0f, 0.0f};
                    } else if constexpr (std::is_same_v<Shape, Capsule>) {
                        collider.shape = ::york::fluid::ColliderShape::Capsule;
                        collider.extents = glm::vec3{shape.radius, shape.height * 0.5f, 0.0f};
                    } else {
                        // A hull (a MeshPart's simplified shape): the box
                        // round its points, in its own frame.
                        if (shape.points.empty()) {
                            usable = false;
                            return;
                        }
                        glm::vec3 lo{shape.points.front()}, hi{shape.points.front()};
                        for (const glm::vec3 &p : shape.points) {
                            lo = glm::min(lo, p);
                            hi = glm::max(hi, p);
                        }
                        collider.shape = ::york::fluid::ColliderShape::Box;
                        collider.position = pose.position + pose.rotation * ((lo + hi) * 0.5f);
                        collider.extents = glm::max((hi - lo) * 0.5f, glm::vec3{0.001f});
                    }
                },
                entry.collider.geometry);
            if (!usable) continue;
            // The surface moves with its body: the velocity at the collider's
            // centre, spinning with the body.
            collider.velocity = entry.linearVelocity +
                                glm::cross(entry.angularVelocity, collider.position - entry.pose.position);
            collider.angularVelocity = entry.angularVelocity;
            collider.friction = std::clamp(entry.collider.material.friction * 0.4f, 0.0f, 1.0f);
            // A film settles into a fixed surface's stain layer, or into a
            // stainable MeshPart's stain texture.
            const auto *mesh = dynamic_cast<const MeshPartInstance *>(simulation_.instance(entry.body));
            const bool stainable = mesh != nullptr && mesh->stainResolution() > 0;
            collider.absorbs = !entry.moving || stainable;
            // A stainable MeshPart takes its films into its stain texture (on
            // the CPU); other fixed surfaces facing up hand them to the layer.
            collider.toLayer = !entry.moving && !stainable;
            const glm::vec3 nearest = glm::clamp(centre, entry.minimum, entry.maximum);
            candidates.push_back({glm::length(nearest - centre), collider,
                                  Owner{entry.body, nullptr, entry.moving, collider.absorbs && collider.toLayer,
                                        entry.dynamic, collider.position - entry.centerOfMass}});
        }
        // Skinned MeshParts: one convex hull per bone, posed with the skeleton,
        // so the liquid meets the surface it draws, not the capsules under it.
        for (MeshPartInstance *mesh : meshes_) {
            if (mesh->isDestroyed() || !mesh->skinned() || !mesh->visible() || mesh->stainResolution() == 0) continue;
            for (const MeshPartInstance::BoneHull &hull : mesh->boneHulls()) {
                const PFrame frame = mesh->jointWorldPFrame(hull.joint);
                const glm::vec3 nearest = glm::clamp(frame.position, low, high);
                const float distance = glm::length(nearest - frame.position);
                if (distance > hull.radius) continue;
                // The speed of the surface: how the bone moved since the last
                // time its hull was sent (a pose jump moves it by no speed).
                PoseSample &sample = poses_[{mesh, hull.joint}];
                if (simTime_ - sample.time > 1.0e-6) {
                    const float dt = static_cast<float>(simTime_ - sample.time);
                    glm::vec3 linear = (frame.position - sample.frame.position) / dt;
                    glm::quat turn = frame.rotation * glm::conjugate(sample.frame.rotation);
                    if (turn.w < 0.0f) turn = -turn;
                    const float sine = glm::length(glm::vec3{turn.x, turn.y, turn.z});
                    glm::vec3 angular{0.0f};
                    if (sine > 1.0e-6f)
                        angular = glm::vec3{turn.x, turn.y, turn.z} / sine * (2.0f * std::atan2(sine, turn.w) / dt);
                    if (sample.time == 0.0 || glm::length(linear) > kMaxSkinSpeed) {
                        linear = glm::vec3{0.0f};
                        angular = glm::vec3{0.0f};
                    }
                    sample.frame = frame;
                    sample.time = simTime_;
                    sample.linear = linear;
                    sample.angular = angular;
                }
                ::york::fluid::Collider collider;
                collider.shape = ::york::fluid::ColliderShape::Hull;
                collider.position = frame.position;
                collider.rotation = frame.rotation;
                collider.extents = glm::vec3{hull.radius, 0.0f, 0.0f};
                collider.hull = hull.planes;
                collider.velocity = sample.linear;
                collider.angularVelocity = sample.angular;
                collider.friction = 0.15f;
                // Settled liquid soaks into the part's stain texture (on the
                // CPU), and liquid sliding over it leaves smears.
                collider.absorbs = true;
                collider.toLayer = false;
                collider.smears = true;
                candidates.push_back({distance, collider,
                                      Owner{physics::BodyHandle{}, nullptr, true, false, false, glm::vec3{0.0f}, mesh}});
            }
        }
        // The nearest first, as many as the solver takes.
        std::ranges::stable_sort(candidates, {}, &Candidate::distance);
        if (candidates.size() > kMaxBodyColliders) {
            const auto fixed = static_cast<std::size_t>(
                std::ranges::count_if(candidates, [](const Candidate &c) { return !c.owner.moving; }));
            std::size_t still = std::max(std::min(fixed, kFixedColliders),
                                         kMaxBodyColliders - std::min(kMaxBodyColliders, candidates.size() - fixed));
            std::size_t moving = kMaxBodyColliders - still;
            std::erase_if(candidates, [&](const Candidate &c) {
                std::size_t &left = c.owner.moving ? moving : still;
                if (left == 0) return true;
                --left;
                return false;
            });
        }
        for (const Candidate &candidate : candidates) {
            frame.colliders.push_back(candidate.collider);
            sent.owners.push_back(candidate.owner);
        }
        // The ground as the plane under the liquid's centre: close enough at
        // the size a body of liquid has.
        for (TerrainInstance *terrain : terrains_) {
            if (terrain->isDestroyed()) continue;
            const float half = terrain->size() * 0.5f;
            for (int x = 0; x <= 4; ++x)
                for (int z = 0; z <= 4; ++z) {
                    const glm::vec2 at = glm::mix(glm::vec2{low.x, low.z}, glm::vec2{high.x, high.z}, glm::vec2{x, z} * 0.25f);
                    // (A hollow between the samples may be lower.)
                    if (std::abs(at.x) <= half && std::abs(at.y) <= half) bottom = std::min(bottom, terrain->heightAt(at.x, at.y) - 4.0f);
                }
            if (std::abs(centre.x) > half || std::abs(centre.z) > half) continue;
            const float ground = terrain->heightAt(centre.x, centre.z);
            if (low.y > ground + 2.0f) continue;
            ::york::fluid::Collider plane;
            plane.shape = ::york::fluid::ColliderShape::Plane;
            plane.position = {centre.x, ground, centre.z};
            const glm::vec3 normal = glm::normalize(terrain->normalAt(centre.x, centre.z));
            plane.rotation = glm::rotation(glm::vec3{0.0f, 1.0f, 0.0f}, normal);
            plane.friction = 0.2f;
            plane.absorbs = true;
            plane.toLayer = true;
            frame.colliders.push_back(plane);
            sent.owners.push_back(Owner{physics::BodyHandle{}, terrain, false, true});
            break;
        }
        if (bottom < std::numeric_limits<float>::max()) frame.killBelow = std::max(frame.killBelow, bottom - kUnderWorld);
    }

    void FluidSystem::gatherGround(::york::fluid::LiquidFrame &frame, const glm::vec3 low, const glm::vec3 high) {
        (void)frame;
        const physics::ColliderProbe probe = simulation_.probeRegion(low, high);
        std::vector<::york::fluid::Ground> ground;
        for (const physics::ColliderProbe::Entry &entry : probe.entries()) {
            if (entry.moving) continue;
            const auto *mesh = dynamic_cast<const MeshPartInstance *>(simulation_.instance(entry.body));
            if (mesh != nullptr && mesh->stainResolution() > 0) continue;
            const PFrame pose = compose(entry.pose, entry.collider.localPose);
            ::york::fluid::Ground g;
            g.position = pose.position;
            g.rotation = pose.rotation;
            bool usable = true;
            std::visit(
                [&]<typename Shape>(const Shape &shape) {
                    using namespace physics::Shapes;
                    if constexpr (std::is_same_v<Shape, Box>) {
                        g.shape = ::york::fluid::ColliderShape::Box;
                        g.extents = glm::vec3{shape.length, shape.height, shape.width} * 0.5f;
                    } else if constexpr (std::is_same_v<Shape, Sphere>) {
                        g.shape = ::york::fluid::ColliderShape::Sphere;
                        g.extents = glm::vec3{shape.radius, 0.0f, 0.0f};
                    } else if constexpr (std::is_same_v<Shape, Capsule>) {
                        g.shape = ::york::fluid::ColliderShape::Capsule;
                        g.extents = glm::vec3{shape.radius, shape.height * 0.5f, 0.0f};
                    } else {
                        if (shape.points.empty()) {
                            usable = false;
                            return;
                        }
                        glm::vec3 lo{shape.points.front()}, hi{shape.points.front()};
                        for (const glm::vec3 &q : shape.points) {
                            lo = glm::min(lo, q);
                            hi = glm::max(hi, q);
                        }
                        g.shape = ::york::fluid::ColliderShape::Box;
                        g.position = pose.position + pose.rotation * ((lo + hi) * 0.5f);
                        g.extents = glm::max((hi - lo) * 0.5f, glm::vec3{0.001f});
                    }
                },
                entry.collider.geometry);
            if (!usable) continue;
            // How fast liquid soaks in: bare ground, wood and fabric drink it,
            // stone a little, metal, glass and plastic not at all.
            const auto *part = dynamic_cast<const BasePart *>(simulation_.instance(entry.body));
            g.porosity = part != nullptr ? porosityOf(part->materialName()) : 0.0f;
            ground.push_back(g);
            if (ground.size() >= 256) break;
        }
        // A version that changes when the ground does (the layer finds its
        // beds again).
        uint64_t hash = 1469598103934665603ull;
        const auto mix = [&hash](const float v) {
            hash ^= std::bit_cast<uint32_t>(v);
            hash *= 1099511628211ull;
        };
        for (const ::york::fluid::Ground &g : ground) {
            mix(g.position.x), mix(g.position.y), mix(g.position.z);
            mix(g.rotation.x), mix(g.rotation.y), mix(g.rotation.z), mix(g.rotation.w);
            mix(g.extents.x), mix(g.extents.y), mix(g.extents.z);
            mix(static_cast<float>(g.shape));
        }
        if (hash != groundHash_) {
            groundHash_ = hash;
            ++groundVersion_;
        }
        ground_ = std::move(ground);
    }

    std::optional<::york::fluid::GroundTerrain> FluidSystem::groundTerrain() {
        for (const TerrainInstance *terrain : terrains_) {
            if (terrain->isDestroyed() || terrain->resolution() < 2) continue;
            if (terrain != terrainSource_ || terrain->version() != terrainVersion_ || !terrainHeights_) {
                terrainSource_ = terrain;
                terrainVersion_ = terrain->version();
                terrainHeights_ = std::make_shared<const std::vector<float>>(terrain->heights());
            }
            ::york::fluid::GroundTerrain out;
            out.heights = terrainHeights_;
            out.resolution = terrain->resolution();
            out.size = terrain->size();
            out.version = terrainVersion_ + (reinterpret_cast<std::uintptr_t>(terrain) << 20);
            return out;
        }
        return std::nullopt;
    }

    void FluidSystem::processSurface(const ::york::fluid::SurfaceReport &report) {
        bool holds = false;
        for (uint32_t slot = 0; slot < kSlots; ++slot) {
            layerHolds_[slot] = report.volume[slot] > kNoVolume || report.residue[slot] > kNoVolume;
            holds = holds || report.volume[slot] > kNoVolume;
        }
        surfaceBusy_ = holds || report.dampCells > 0 || !report.spills.empty();
        lastSurface_ = report;
    }

    void FluidSystem::update(const float seconds) {
        if (rendered() && hasLiquid() && ++untaken_ >= 2) {
            // Nothing is drawing the world: step the liquid here instead.
            untaken_ = 0;
            try {
                deliver(stepNow_(buildFrame()));
            } catch (const std::exception &error) {
                std::cerr << "[fluid] liquid step failed: " << error.what() << '\n';
            }
        }
        std::vector<::york::fluid::LiquidResult> inbox;
        inbox.swap(inbox_);
        for (const ::york::fluid::LiquidResult &result : inbox) process(result);

        stepThreads(seconds);

        if (partsRemoved_) {
            partsRemoved_ = false;
            for (FluidInstance *fluid : fluids_) {
                std::vector<std::uint64_t> gone;
                for (const fluid::WallRun &run : fluid->wallRuns().runs())
                    if (run.body != 0 && std::ranges::find(gone, run.body) == gone.end()) {
                        const PhysicalInstance *part = simulation_.instance(physics::BodyHandle{run.body});
                        if (part == nullptr || part->isDestroyed()) gone.push_back(run.body);
                    }
                for (const std::uint64_t body : gone) fluid->wallRuns().removeBody(body);
            }
        }
        if (seconds > 0.0f)
            for (FluidInstance *fluid : fluids_) {
                if (fluid->wallRuns().size() == 0) continue;
                const FluidMaterialInstance *material = fluid->effectiveMaterial();
                fluid->wallRuns().setSettings((material != nullptr ? *material : water_).wallRunSettings());
                std::vector<fluid::WallDrain> drained;
                fluid->wallRuns().step(seconds, drained);
                // What reached the floor joins the Fluid's pool there.
                const std::optional<uint32_t> slot = slotOf(*fluid);
                if (!slot) continue;
                for (const fluid::WallDrain &drain : drained)
                    drains_.push_back(::york::fluid::SurfaceDeposit{drain.position, drain.volume, *slot});
            }
    }

    void FluidSystem::releaseIdle() {
        // A Fluid with nothing left (bulk, spray, pools, residue or liquid
        // on walls) gives its slot back.
        for (uint32_t slot = 0; slot < kSlots; ++slot) {
            FluidInstance *fluid = slots_[slot];
            if (fluid == nullptr || justDrained_[slot] > 0) continue;
            if (fluid->particleCount() == 0 && fluid->sprayCount() == 0 && fluid->pendingCount() == 0 &&
                !fluid->sprayPending() && fluid->streams().empty() && !layerHolds_[slot] &&
                fluid->wallRuns().liquidVolume() <= 0.0) {
                slots_[slot] = nullptr;
                draining_[slot] = kDrainFrames;
            }
        }
    }

    void FluidSystem::process(const ::york::fluid::LiquidResult &result) {
        if (result.surface) processSurface(*result.surface);
        // Only the surface layer stepped that frame.
        if (!result.solved) {
            releaseIdle();
            return;
        }
        const ::york::fluid::Report &report = result.report;
        lastReport_ = report;
        if (report.hasBounds) {
            known_ = std::pair{report.boundsMin, report.boundsMax};
            knownSpeed_ = report.maxSpeed;
        } else if (report.particles == 0) {
            known_.reset();
        }
        const auto found = std::ranges::find(sent_, result.sequence, &Sent::sequence);
        if (found == sent_.end()) return;
        const Sent sent = std::move(*found);
        sent_.erase(sent_.begin(), found + 1);

        // Readback is delayed; collider indices only identify owners from the
        // submitted frame. Translate the reported torque to that frame's body
        // centre of mass, then apply the world-space change in momentum once.
        if (!report.massOverflow && report.lostBlocks == 0) {
            const std::size_t count = std::min(sent.owners.size(), report.colliderImpulses.size());
            for (std::size_t slot = 0; slot < count; ++slot) {
                const Owner &owner = sent.owners[slot];
                const auto &reaction = report.colliderImpulses[slot];
                if (!owner.reacts || reaction.invalid) continue;
                simulation_.applyReactionImpulse(owner.body, reaction.linear,
                    reaction.angular + glm::cross(owner.centerToCollider, reaction.linear));
            }
        }

        // Counts: the report's, plus what went in after the frame it answers.
        for (uint32_t slot = 0; slot < kSlots; ++slot) {
            FluidInstance *fluid = slots_[slot];
            if (fluid == nullptr || sent.slots[slot] != fluid) continue;
            // Emitted and not yet sent counts too.
            int since = fluid->pendingCount();
            for (const Sent &later : sent_)
                if (later.slots[slot] == fluid) since += later.emitted[slot];
            const auto reported = static_cast<int>(report.materials[slot].count);
            fluid->setReportedCount(reported, since);
            // Spray: the report's, plus droplets sent after the frame it answers.
            int spraySince = 0;
            for (const Sent &later : sent_)
                if (later.slots[slot] == fluid) spraySince += later.sprayEmitted[slot];
            const auto sprayReported = static_cast<int>(report.sprayCounts[slot]);
            fluid->setSprayReportedCount(sprayReported + spraySince);
        }
        releaseIdle();

        // Impacts, merged per Fluid, collider, kind and few-centimetre cell.
        // Settled films the solver absorbed (Impact::kFilm) are merged the
        // same way and go to the stain layer only: they are not impacts.
        // Spray deposits (Impact::kSprayDeposit) are impacts whose liquid
        // left the solver where it struck: all of them stain.
        struct Merged {
            glm::vec3 position{0.0f};
            glm::vec3 normal{0.0f};
            float speed{0.0f};
            float volume{0.0f};
            float layered{0.0f}; // of it, what the surface layer took on the GPU
            bool absorbed{false};
            bool left{false};    // it left the solver here (a film or a spray deposit)
            bool smear{false};   // liquid sliding over a stainable surface (Impact::kSmear)
            bool fire{true};
            std::vector<glm::vec4> drops; // spray deposits: xyz where, w m^3
        };
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, int, int, int>, Merged> merged;
        for (const ::york::fluid::Impact &impact : report.impacts) {
            if (impact.material >= kSlots || !(impact.volume > 0.0f)) continue;
            // Liquid that went into open water is the water's now, whole.
            if (impact.absorbed == ::york::fluid::Impact::kWater) {
                if (waterSink_) waterSink_(impact.position, impact.particle);
                continue;
            }
            const bool smear = impact.absorbed == ::york::fluid::Impact::kSmear;
            const glm::ivec3 cell{glm::floor(impact.position / (smear ? kSmearCell : kImpactCell))};
            Merged &m = merged[{impact.material, impact.collider, impact.absorbed, cell.x, cell.y, cell.z}];
            m.absorbed = impact.absorbed == ::york::fluid::Impact::kFilm;
            m.smear = smear;
            m.left = impact.absorbed != ::york::fluid::Impact::kStruck && !smear;
            m.fire = !m.absorbed && !smear;
            m.position += impact.position * impact.volume;
            m.normal += impact.normal * impact.volume;
            m.speed = std::max(m.speed, impact.speed);
            m.volume += impact.volume;
            // Spray deposits also keep where each drop landed: placed at
            // the cell's centroid, a burst's many fine drops on a wall turn
            // into a grid of spots 4 cm apart.
            if (impact.absorbed == ::york::fluid::Impact::kSprayDeposit)
                m.drops.push_back(glm::vec4{impact.position, impact.volume});
            // The surface layer read this one on the GPU (shaders/surface/
            // deposit.comp, the same test): its volume is the layer's.
            if (impact.absorbed != ::york::fluid::Impact::kStruck && !smear &&
                impact.normal.y >= ::york::fluid::SurfaceLayer::kFloorNormal &&
                (impact.collider == ::york::fluid::Impact::kContainer ||
                 (impact.collider < sent.owners.size() && impact.collider < 128 && sent.owners[impact.collider].layer)))
                m.layered += impact.volume;
        }
        std::array<std::vector<std::pair<uint32_t, Merged>>, kSlots> perSlot;
        // Wall runs end at the floor under them (the layer's ground).
        const std::optional<::york::fluid::GroundTerrain> terrain = groundTerrain();
        for (const auto &[key, m] : merged) perSlot[std::get<0>(key)].emplace_back(std::get<1>(key), m);
        for (uint32_t slot = 0; slot < kSlots; ++slot) {
            auto &list = perSlot[slot];
            FluidInstance *fluid = sent.slots[slot];
            if (list.empty() || fluid == nullptr || std::ranges::find(fluids_, fluid) == fluids_.end()) continue;
            // Every entry stains (an absorbed film's and a spray deposit's
            // volume left the solver there); at most kMaxEventsPerReport
            // impacts, the largest, fire Impacted.
            const auto impacts = std::ranges::stable_partition(list, [](const auto &entry) { return entry.second.absorbed; });
            if (static_cast<std::size_t>(impacts.size()) > kMaxEventsPerReport) {
                std::ranges::stable_sort(impacts, std::ranges::greater{}, [](const auto &entry) { return entry.second.volume; });
                for (auto entry = impacts.begin() + kMaxEventsPerReport; entry != impacts.end(); ++entry)
                    entry->second.fire = false;
            }
            for (const auto &[collider, m] : list) {
                const FluidMaterialInstance *material = fluid->effectiveMaterial();
                if (material == nullptr) material = &water_;
                FluidImpact impact;
                impact.position = m.position / m.volume;
                const float length = glm::length(m.normal);
                // Volume-weighted (a spray droplet's is ~1e-9 m^3): relative to it.
                impact.normal = length > 1.0e-3f * m.volume ? m.normal / length : glm::vec3{0.0f, 1.0f, 0.0f};
                impact.speed = m.speed;
                impact.volume = m.volume;
                const Owner *owner = collider < sent.owners.size() ? &sent.owners[collider] : nullptr;
                bool fixed = collider == ::york::fluid::Impact::kContainer;
                std::uint64_t body = 0;
                if (owner != nullptr) {
                    if (owner->terrain != nullptr) {
                        if (std::ranges::find(terrains_, owner->terrain) != terrains_.end()) impact.hit = owner->terrain;
                        fixed = true;
                    } else if (owner->skin != nullptr) {
                        // A bone hull stands for its MeshPart (which may be gone by now).
                        if (std::ranges::find(meshes_, owner->skin) != meshes_.end()) impact.hit = owner->skin;
                        fixed = false;
                    } else if (PhysicalInstance *part = simulation_.instance(owner->body);
                               part != nullptr && !part->isDestroyed()) {
                        impact.hit = part;
                        fixed = !owner->moving;
                        body = owner->body.value;
                    }
                }
                // Liquid that left the solver here (a film, a spray deposit)
                // and the layer did not take: a MeshPart's stain, a wall run,
                // or (a ceiling, a moving part's top) the pool under it.
                const bool left = m.left;
                const float own = m.volume - m.layered;
                auto *mesh = dynamic_cast<MeshPartInstance *>(impact.hit);
                if (m.smear) {
                    // The strip of the surface the sliding liquid wetted. Its
                    // volume over its width is the film it drew out.
                    if (mesh != nullptr && mesh->stainResolution() > 0 && fluid->stainsEnabled()) {
                        const float radius = std::clamp(std::cbrt(FluidInstance::kParticleVolume), 0.006f, 0.012f);
                        const float film = m.volume / (std::numbers::pi_v<float> * radius * radius);
                        const StainLook look = stainLookOf(*material);
                        mesh->stain(impact.position, radius, look.color,
                                    std::clamp(film / kOpaqueFilm, 0.04f, 1.0f) * look.strength, 1.0f, look.residue,
                                    look.clot, look.dryRate);
                    }
                    continue;
                }
                if (mesh != nullptr && mesh->stainResolution() > 0) {
                    // (A film it took with Stains off soaks in unseen.)
                    if (fluid->stainsEnabled()) {
                        // The film the landing spreads to on cloth or skin.
                        const float film = std::max(material->wallRunSettings().filmThickness, 1.0e-4f);
                        const float radius = std::clamp(std::sqrt(m.volume / film / std::numbers::pi_v<float>),
                                                        0.008f, 0.2f);
                        const StainLook look = stainLookOf(*material);
                        const float amount = std::clamp(m.volume / kFullStainVolume, 0.05f, 1.0f) * look.strength;
                        mesh->stain(impact.position, radius, look.color, amount, 1.0f, look.residue, look.clot,
                                    look.dryRate);
                    }
                } else if (left && own > 0.0f) {
                    const glm::vec3 off = impact.position + impact.normal * 0.02f;
                    const std::optional<float> floor =
                        ::york::fluid::SurfaceLayer::bedBelow(ground_, terrain ? &*terrain : nullptr, off);
                    const float drop = floor ? std::max(impact.position.y - *floor, 0.0f)
                                             : std::numeric_limits<float>::infinity();
                    fluid->wallRuns().setSettings(material->wallRunSettings());
                    const glm::vec3 velocity = -impact.normal * impact.speed;
                    const std::uint64_t on = fixed ? body : 0;
                    if (!fluid->wallRuns().deposit(impact.position, impact.normal, velocity, 0.0f, on, drop))
                        drains_.push_back(::york::fluid::SurfaceDeposit{off, own, slot});
                    else if (m.drops.empty())
                        fluid->wallRuns().deposit(impact.position, impact.normal, velocity, own, on, drop);
                    else
                        // Each spray drop where it struck (its share of what
                        // the layer did not take).
                        for (const glm::vec4 &d : m.drops)
                            fluid->wallRuns().deposit(glm::vec3{d}, impact.normal, velocity, own * d.w / m.volume, on,
                                                      drop + (glm::vec3{d}.y - impact.position.y));
                }
                if (!m.fire) continue;
                fluid->Impacted.fire(impact);
                // A handler may have removed the Fluid.
                if (std::ranges::find(fluids_, fluid) == fluids_.end()) break;
            }
        }
    }

    void FluidSystem::build(std::vector<render::FluidDraw> &draws) {
        std::size_t drawn = 0;
        for (FluidInstance *fluid : fluids_)
            if (slotOf(*fluid) || fluid->wallRuns().size() > 0 || fluid->threadsBusy() || !fluid->marks().empty()) ++drawn;
        // Sized before any is filled, so the spans handed out stay valid.
        stainStore_.resize(drawn);
        threadStore_.resize(drawn);
        trailStore_.resize(drawn);
        sheetStore_.resize(drawn);
        std::size_t index = 0;
        for (FluidInstance *fluid : fluids_) {
            const std::optional<uint32_t> slot = slotOf(*fluid);
            if (!slot && fluid->wallRuns().size() == 0 && !fluid->threadsBusy() && fluid->marks().empty()) continue;
            std::vector<render::FluidSegment> &threads = threadStore_[index];
            std::vector<render::FluidSegment> &trails = trailStore_[index];
            threads.clear();
            trails.clear();
            std::vector<render::FluidSheetVertex> &sheets = sheetStore_[index];
            sheets.clear();
            fluid->threads().build(threads);
            fluid->threads().buildSheets(sheets);
            fluid->skinRuns().build(trails, threads);
            // Its wall runs, drawn as decals.
            std::vector<render::FluidStain> &stains = stainStore_[index++];
            const fluid::WallRuns &walls = fluid->wallRuns();
            const auto runs = walls.runs();
            stains.resize(runs.size());
            for (std::size_t i = 0; i < runs.size(); ++i) {
                const fluid::WallRun &run = runs[i];
                stains[i] = render::FluidStain{
                    glm::vec4{run.position, run.radius},
                    glm::vec4{run.normal, walls.thickness(run)},
                    glm::vec4{run.along, run.elongation},
                    glm::vec4{static_cast<float>(run.seed & 0xFFFFFFu) / static_cast<float>(0xFFFFFF),
                              walls.dryness(run), run.runLength, run.splash},
                };
            }
            fluid->marks().build(stains);
            const FluidMaterialInstance *material = fluid->effectiveMaterial();
            if (material == nullptr) material = &water_;
            render::FluidDraw draw;
            draw.stains = stains;
            draw.threads = threads;
            draw.trails = trails;
            draw.sheets = sheets;
            draw.run = slot ? static_cast<int32_t>(*slot) : render::FluidDraw::kCpu;
            draw.radius = fluid->particleSize();
            draw.radiusScale = fluid->particleSize() / kNaturalRadius;
            draw.absorption = material->extinction();
            draw.opacity = material->opacity();
            draw.albedo = material->albedo();
            draw.roughness = material->roughness();
            draw.scattering = material->scattering();
            draw.reflectance = material->reflectance();
            draw.ior = material->indexOfRefraction();
            draw.stretch = fluid->shutterTime();
            draw.maxStretch = fluid->maxStretch();
            const ::york::fluid::SurfaceMaterial surface = material->surfaceMaterial(fluid->stainsEnabled());
            draw.surfaceFilm = surface.filmDepth;
            draw.surfacePool = surface.poolDepth;
            draw.driedColor = material->driedColor();
            draw.wetting = material->wetting();
            draw.iridescence = material->iridescence();
            draw.castShadows = fluid->castShadows();
            draw.spray = slot.has_value();
            draws.push_back(draw);
        }
    }
}
