// FluidTest: the World's liquid (Fluid, FluidMaterial, FluidSystem) on the
// GPU solver, the surface layer its settled films become, and the wall
// runs (WallRuns, pure arithmetic).
//
// The GPU half runs the FluidSystem standalone (its own headless device, as a
// server or a headless engine does); without a Vulkan device it is skipped
// (77) after the parts that need no GPU have passed.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <numbers>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "engine/animation/skeleton.hxx"
#include "engine/core/engine.hxx"
#include "engine/core/world/world.hxx"
#include "engine/fluid/fluid_instance.hxx"
#include "engine/fluid/fluid_material.hxx"
#include "engine/fluid/fluid_wall_runs.hxx"
#include "engine/fluid/fluid_system.hxx"
#include "engine/fluid/water_body.hxx"
#include "engine/fluid/water_system.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "compute/context.hxx"
#include "render/device.hxx"
#include "types/animation_data.hxx"

namespace {
    using namespace york::engine;
    using namespace york::engine::physics;
    namespace gpu = ::york::fluid;

    constexpr int kSkip = 77;

    void check(const bool condition, const std::string &message) {
        if (!condition) throw std::runtime_error(message);
    }

    Part *addBox(World &world, const glm::vec3 position, const glm::vec3 size, const BodyMode mode) {
        auto box = std::make_unique<Part>(Part::Shape::Box, size);
        Collider collider;
        collider.geometry = Shapes::Box{size.x, size.z, size.y};
        box->setColliders({collider});
        box->setBodyMode(mode);
        box->setPosition(position);
        Part *raw = box.get();
        world.addChild(std::move(box));
        return raw;
    }

    FluidInstance *addFluid(World &world, const std::string_view preset) {
        auto fluid = std::make_unique<FluidInstance>();
        // These are the solver's tests: little liquid too goes to it, not to threads.
        fluid->setThreadsEnabled(false);
        auto material = std::make_unique<FluidMaterialInstance>();
        material->setPreset(preset);
        fluid->addChild(std::move(material));
        FluidInstance *raw = fluid.get();
        world.addChild(std::move(fluid));
        return raw;
    }

    // What these tests count in and were measured at: five ticks a drawn frame.
    const york::engine::physics::SimulationSettings kTicks{.fixedTimeStep = 1.0f / 300.0f, .substeps = 8, .solverIterations = 16};

    // Physics ticks (300 Hz) for `seconds`, the engine's per-frame update at 60 Hz.
    void run(Simulation &simulation, FluidSystem &fluids, const float seconds) {
        const int ticks = static_cast<int>(std::lround(seconds * 300.0f));
        for (int tick = 0; tick < ticks; ++tick) {
            simulation.step();
            if (tick % 5 == 4) fluids.update(1.0f / 60.0f);
        }
    }

    // ---- No GPU needed ---------------------------------------------------------

    // Presets set what the solver is given; any edit makes the material Custom.
    void testPresets() {
        FluidMaterialInstance material;
        check(material.preset() == "Water", "a new FluidMaterial is water");
        const gpu::Material water = material.solverMaterial();
        check(water.density == 1000.0f && water.viscosity == 0.001f && water.shearModulus == 0.0f &&
                  std::abs(water.surfaceTension - 0.072f) < 1e-6f,
              "Water maps to water's density, viscosity and surface tension");

        material.setPreset("Honey");
        const gpu::Material honey = material.solverMaterial();
        check(honey.viscosity == 10.0f && honey.density == 1420.0f, "Honey is 10 Pa*s at 1420 kg/m^3");

        material.setPreset("Gelatin");
        const gpu::Material gel = material.solverMaterial();
        check(gel.shearModulus > 1000.0f && gel.yieldStress > 0.0f, "Gelatin is an elastic solid that yields");

        material.setPreset("Mud");
        const gpu::Material mud = material.solverMaterial();
        check(mud.flowIndex < 1.0f && mud.yieldStress > 0.0f && material.opacity() == 1.0f,
              "Mud is opaque, shear-thinning and has a yield stress");

        material.setPreset("Blood");
        check(material.extinction().r < material.extinction().g, "blood keeps red and absorbs green");
        const glm::vec3 stain = material.stainColor();
        check(stain.r > stain.g * 3.0f, "blood stains red");

        material.setPreset("Oil");
        check(material.iridescence() > 0.0f && material.wallRunSettings().dryTime == 0.0f, "oil shimmers and never dries");
        check(material.surfaceMaterial(true).evaporation == 0.0f, "an oil pool never evaporates");
        material.setPreset("Blood");
        const gpu::SurfaceMaterial bloodPool = material.surfaceMaterial(true);
        check(bloodPool.evaporation > 0.0f && bloodPool.solids > 0.0f && bloodPool.staining > 0.0f,
              "a blood pool dries to a residue that stains");
        check(material.surfaceMaterial(false).solids == 0.0f, "with Stains off it leaves no residue");
        material.setPreset("Honey");
        const gpu::SurfaceMaterial honeyPool = material.surfaceMaterial(true);
        material.setPreset("Water");
        const gpu::SurfaceMaterial waterPool = material.surfaceMaterial(false);
        check(honeyPool.viscosity > 1000.0f * waterPool.viscosity && honeyPool.poolDepth > waterPool.poolDepth,
              "honey creeps and stands deeper than water");
        material.setPreset("Oil");

        // Setting a value it already has keeps the preset (a saved preset
        // loads its own values back); changing one makes it Custom.
        material.setPreset("Honey");
        material.setDensity(1420.0f);
        check(material.preset() == "Honey", "re-setting the preset's own value keeps the preset");
        material.setViscosity(2.0f);
        check(material.preset() == "Custom" && material.solverMaterial().viscosity == 2.0f,
              "an edited material is Custom with the edit");
        bool refused = false;
        try {
            material.setPreset("Lava");
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        check(refused, "an unknown preset is refused");
        std::cout << "presets: ok\n";
    }

    // Emit, EmitBox and EmitStream lay particles at the solver's spacing.
    // Liquid that is threads: what is let out is in the air or has landed,
    // whichever way it left, and nothing passes the floor.
    void testThreadsKeepTheirVolume() {
        const york::engine::fluid::Threads::Sweep floor = [](const glm::vec3 from, const glm::vec3 to) -> std::optional<york::engine::fluid::ThreadHit> {
            if (from.y < 0.0f || to.y >= 0.0f) return std::nullopt;
            const float share = from.y / std::max(from.y - to.y, 1.0e-9f);
            return york::engine::fluid::ThreadHit{share, glm::mix(from, to, share), {0.0f, 1.0f, 0.0f}, 0};
        };
        const glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        for (const int way : {0, 1, 2, 3}) {
            york::engine::fluid::Threads threads;
            double let = 0.0, landed = 0.0;
            std::vector<york::engine::fluid::ThreadLanding> landings;
            for (int frame = 0; frame < 240; ++frame) {
                const float dt = frame % 7 == 0 ? 1.0f / 25.0f : 1.0f / 60.0f; // a slow frame now and then
                if (way == 0 && frame % 20 == 0 && frame < 120) threads.drop({0, 1, 0}, {}, 5.0e-8f, 0.004f), let += 5.0e-8;
                if (way == 1 && frame == 0) threads.splash({0, 1, 0}, {2, 1, 0}, 6.0e-6f, 0.5f), let += 6.0e-6;
                if (way == 2 && frame < 60) threads.pour(1, {0, 1, 0}, {1, 0, 0}, 1.0e-5f * dt, dt, gravity), let += 1.0e-5 * dt;
                if (way == 3 && frame < 60) threads.sheet(1, {0, 1, 0}, {0.2f, 1, 0}, {0, 0, 0.4f}, 5.0e-5f * dt, dt, gravity), let += 5.0e-5 * dt;
                landings.clear();
                threads.step(dt, gravity, floor, landings);
                for (const auto &landing : landings) {
                    landed += landing.volume;
                    check(std::abs(landing.hit.position.y) < 1.0e-3f, "a thread lands on the floor");
                }
                check(std::abs(threads.volume() + landed - let) < 0.002 * let + 1.0e-12, "threads neither make nor lose liquid");
                check(threads.points() <= york::engine::fluid::Threads::kMaxPoints, "threads stay within their budget");
                std::vector<york::render::FluidSegment> segments;
                threads.build(segments);
                for (const auto &segment : segments)
                    check(std::isfinite(segment.a.x + segment.b.y + segment.a.w + segment.b.w + segment.params.x) && segment.a.w >= 0.0f,
                          "a thread is drawn with finite, positive sizes");
            }
            check(threads.empty(), "in the end all of it has landed");
        }
    }

    void testEmits() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        // A stand-in renderer: the frames the system would hand it.
        std::vector<gpu::LiquidFrame> frames;
        fluids.setRenderer([&frames](const gpu::LiquidFrame &frame) {
            frames.push_back(frame);
            return std::vector<gpu::LiquidResult>{};
        });
        FluidInstance *fluid = addFluid(world, "Honey");
        const float v0 = FluidInstance::kParticleVolume;

        // 10.5 particles' worth: 10 now, the half carried over.
        check(fluid->emit({0, 1, 0}, {0, 0, 0}, 10.5f * v0, 0.0f) == 10, "Emit lays volume / particle volume");
        check(fluid->emit({0, 1, 0}, {0, 0, 0}, 0.6f * v0, 0.0f) == 1, "the remainder carries over");
        // A cone of 0.3 rad round +x at 4 m/s.
        fluid->emit({0, 1, 0}, {4, 0, 0}, 200.0f * v0, 0.3f);
        // A 3 x 3 x 3 block, rotated.
        const PFrame frame{.position = {0, 2, 0}, .rotation = glm::angleAxis(0.5f, glm::vec3{0, 1, 0})};
        check(fluid->emitBox(frame, glm::vec3{3.0f * FluidInstance::kSpacing}, {}) == 27, "EmitBox fills at the spacing");
        check(fluid->particleCount() == 238, "the count includes what is not sent yet");

        const std::optional<gpu::LiquidFrame> taken = fluids.takeFrame();
        check(taken && taken->emits.size() == 238, "a frame carries every emitted particle");
        check(taken->materials.size() == 1 && taken->materials[0].viscosity == 10.0f,
              "the frame's material table holds the Fluid's material in its slot");
        int inCone = 0;
        for (std::size_t i = 11; i < 211; ++i) {
            const glm::vec3 v = taken->emits[i].velocity;
            if (std::abs(glm::length(v) - 4.0f) < 1e-3f && v.x / glm::length(v) >= std::cos(0.3f) - 1e-4f) ++inCone;
        }
        check(inCone == 200, "a spread emit keeps its speed and stays within the cone");

        // A jet 2 m/s down, 1 cm across: a 5-particle disk every 7.5 mm.
        fluid->emitStream({0, 1, 0}, {0, -2, 0}, 0.01f, 1.0f, 0.5f);
        // A layer due tau into a frame goes in at origin - v tau, so each
        // frame's layers lie one spacing apart up the jet from the nozzle.
        int emitted = 0;
        bool spaced = true;
        for (int f = 0; f < 40; ++f) {
            for (int tick = 0; tick < 5; ++tick) simulation.step();
            const std::optional<gpu::LiquidFrame> next = fluids.takeFrame();
            if (!next) continue;
            emitted += static_cast<int>(next->emits.size());
            std::set<float> heights;
            for (const gpu::EmitParticle &p : next->emits) heights.insert(p.position.y);
            spaced = spaced && heights.size() * 5 == next->emits.size();
            float previous = -1.0f;
            for (const float y : heights) {
                if (previous >= 0.0f) spaced = spaced && std::abs(y - previous - FluidInstance::kSpacing) < 1e-5f;
                spaced = spaced && y >= 1.0f - 1e-5f && y <= 1.0f + 2.0f * next->dt + 1e-5f;
                previous = y;
            }
        }
        const int expected = static_cast<int>(std::round(0.5f * 2.0f / FluidInstance::kSpacing)) * 5;
        std::cout << "stream: " << emitted << " particles (expected about " << expected << ")\n";
        check(std::abs(emitted - expected) <= 10 && emitted % 5 == 0, "a stream lays one disk per spacing travelled");
        check(spaced, "a frame's layers are whole disks a spacing apart, behind the nozzle by their time");

        // A host stepping the world without drawing it: the system steps the
        // liquid itself after two undrawn frames.
        frames.clear();
        fluid->emit({0, 1, 0}, {}, v0, 0.0f);
        run(simulation, fluids, 0.1f);
        check(!frames.empty(), "undrawn frames are stepped through the renderer anyway");

        fluid->clear();
        const std::optional<gpu::LiquidFrame> cleared = fluids.takeFrame();
        check(cleared && (cleared->clearMask & 1u) != 0, "Clear sends its slot's clear");
        std::cout << "emits: ok\n";
    }


    // Rendered mode, reports one to two frames late: liquid emitted far from
    // any reported liquid keeps the solids under it in the frames after its
    // own, before its report is back (else it fell through the floor).
    void testSolidsRoundInFlightEmits() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        fluids.setRenderer([](const gpu::LiquidFrame &) { return std::vector<gpu::LiquidResult>{}; });
        addBox(world, {0.0f, -0.5f, 0.0f}, {1.0f, 1.0f, 1.0f}, BodyMode::Static);
        addBox(world, {6.0f, -0.5f, 0.0f}, {1.0f, 1.0f, 1.0f}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world, "Blood");
        fluid->emit({6.0f, 0.05f, 0.0f}, {0.0f, -1.0f, 0.0f}, 20.0f * FluidInstance::kParticleVolume, 0.0f);
        const auto floorSent = [&](const char *when) {
            const auto &colliders = fluids.lastColliders();
            const bool sent = std::ranges::any_of(colliders, [&](const gpu::Collider &c) {
                return c.shape == gpu::ColliderShape::Box && std::abs(c.position.x - 6.0f) < 1e-3f;
            });
            check(sent, std::string{"the floor under the emitted liquid is sent "} + when);
        };
        for (int tick = 0; tick < 5; ++tick) simulation.step();
        check(fluids.takeFrame().has_value(), "a frame with the emit");
        floorSent("with the emit");
        for (int frame = 0; frame < 2; ++frame) {
            for (int tick = 0; tick < 5; ++tick) simulation.step();
            check(fluids.takeFrame().has_value(), "a frame after the emit");
            floorSent("while its report is not back");
        }
        std::cout << "in-flight emits keep their solids: ok\n";
    }

    // More bodies in the liquid than the solver takes colliders: the floor is still sent
    // (without it the liquid falls out of the world), and so are as many bodies as fit.
    void testCrowdLeavesTheFloor() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        fluids.setRenderer([](const gpu::LiquidFrame &) { return std::vector<gpu::LiquidResult>{}; });
        for (int k = 0; k < 300; ++k) addBox(world, {0.0f, 0.05f, 0.0f}, {0.5f, 0.5f, 0.5f}, BodyMode::Dynamic);
        addBox(world, {0.0f, -0.5f, 0.0f}, {20.0f, 1.0f, 20.0f}, BodyMode::Static);
        addBox(world, {0.0f, -7.0f, 0.0f}, {1.0f, 2.0f, 1.0f}, BodyMode::Static);  // the lowest thing under it
        addBox(world, {90.0f, -50.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, BodyMode::Static); // lower, but nowhere near
        FluidInstance *fluid = addFluid(world, "Blood");
        fluid->emit({0.0f, 0.05f, 0.0f}, {0.0f, -4.0f, 0.0f}, 20.0f * FluidInstance::kParticleVolume, 0.0f);
        const auto frame = fluids.takeFrame();
        check(frame.has_value(), "a frame with the emit");
        check(frame->colliders.size() == 127, "the crowd fills the colliders, not " + std::to_string(frame->colliders.size()));
        check(std::ranges::any_of(frame->colliders, [](const gpu::Collider &c) { return std::abs(c.position.y + 0.5f) < 1e-3f; }),
              "the floor is among them");
        check(std::ranges::none_of(frame->colliders, [](const gpu::Collider &c) { return c.position.y < -1.0f; }),
              "nothing out of reach is");
        check(std::abs(frame->killBelow + 9.0f) < 0.01f, "liquid is given up a metre under the lowest solid, not at " +
              std::to_string(frame->killBelow));
        std::cout << "a crowd leaves the floor its place: ok\n";
    }

    // ---- On the GPU ------------------------------------------------------------

    void testDelayedLiquidReaction() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        fluids.setRenderer([](const gpu::LiquidFrame &) { return std::vector<gpu::LiquidResult>{}; });
        FluidInstance *water = addFluid(world, "Water");
        const auto makeHit = [&]() {
            check(water->emitBox(PFrame{.position = {-0.06f, 0.0f, 0.0f}},
                                 {0.03f, 0.03f, 0.03f}, {1.0f, 0.0f, 0.0f}) > 0, "test water emitted");
            const auto frame = fluids.takeFrame();
            check(frame && frame->colliders.size() == 1, "one collider in queued frame");
            gpu::LiquidResult hit;
            hit.sequence = frame->sequence;
            hit.report.colliderImpulses.push_back({{0.1f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}});
            return hit;
        };
        Part *old = addBox(world, {0.0f, 0.0f, 0.0f}, {0.2f, 0.2f, 0.2f}, BodyMode::Dynamic);
        const auto stale = makeHit();
        old->destroy();
        Part *replacement = addBox(world, {0.0f, 0.0f, 0.0f}, {0.2f, 0.2f, 0.2f}, BodyMode::Dynamic);
        const auto handle = simulation.bodyFor(*replacement).value();
        const float expected = simulation.body(handle)->inverseMass * 0.1f;
        auto invalid = makeHit();
        invalid.report.colliderImpulses.front().invalid = true;
        const auto valid = makeHit();
        fluids.deliver({stale, invalid, valid, valid});
        fluids.update(0.0f);
        check(std::abs(simulation.body(handle)->linearVelocity.x - expected) < 1e-5f,
              "stale, invalid or duplicate readback changed the replacement body's momentum");
        std::cout << "delayed readback: removed owner, invalid sum and duplicate ignored" << std::endl;
    }

    void testLiquidReactionMovesBody(BodyMode mode) {
        World world;
        Simulation simulation{world, kTicks};
        auto settings = simulation.settings();
        settings.gravity = glm::vec3{0.0f};
        simulation.setSettings(settings);
        FluidSystem fluids{world, simulation};
        Part *target = addBox(world, {0.0f, 0.0f, 0.0f}, {0.12f, 0.3f, 0.3f}, mode);
        target->setMass(1.0f);
        const BodyHandle handle = simulation.bodyFor(*target).value();
        FluidInstance *water = addFluid(world, "Water");
        check(water->emitBox(PFrame{.position = {-0.19f, 0.0f, 0.08f}},
                             {0.06f, 0.06f, 0.06f}, {2.0f, 0.0f, 0.0f}) > 0, "test water emitted");
        float maxReaction = 0.0f, maxAngular = 0.0f;
        for (int frame = 0; frame < 18; ++frame) {
            run(simulation, fluids, 1.0f / 60.0f);
            if (const auto &report = fluids.lastReport())
                for (const auto &reaction : report->colliderImpulses) {
                    maxReaction = std::max(maxReaction, reaction.linear.x);
                    maxAngular = std::max(maxAngular, reaction.angular.y);
                }
        }
        const RigidBody *body = simulation.body(handle);
        check(fluids.gpuAvailable() && body != nullptr && maxReaction > 0.001f && maxAngular > 0.00001f,
              "off-centre liquid strike generated no GPU linear and angular reaction");
        std::cout << "two-way coupling mode=" << static_cast<int>(mode)
                  << " GPU Nx*s=" << maxReaction << " GPU Ny*m*s=" << maxAngular
                  << " body vx=" << body->linearVelocity.x << " wy=" << body->angularVelocity.y
                  << " x=" << body->worldPose.position.x << std::endl;
        if (mode == BodyMode::Dynamic)
            check(body->linearVelocity.x > 0.01f && body->worldPose.position.x > 0.001f &&
                      body->angularVelocity.y > 0.01f,
                  "GPU reaction did not translate and rotate the dynamic body");
        else
            check(body->linearVelocity == glm::vec3{0.0f} && body->angularVelocity == glm::vec3{0.0f} &&
                      body->worldPose.position == glm::vec3{0.0f},
                  "a fixed or kinematic collider moved from a fluid reaction");
    }

    // Liquid poured onto a floor appears on the GPU, lands, fires Impacted
    // with the floor as `hit`, and settles into a pool in the surface layer.
    void testPourOntoFloor() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        Part *floor = addBox(world, {0.0f, -0.5f, 0.0f}, {2.0f, 1.0f, 2.0f}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world, "Blood");
        std::vector<FluidImpact> impacts;
        auto connection = fluid->Impacted.connect([&impacts](const FluidImpact &impact) { impacts.push_back(impact); });
        const int added = fluid->emitBox(PFrame{.position = {0.0f, 0.2f, 0.0f}}, glm::vec3{0.06f}, {0.0f, -1.0f, 0.0f});
        check(added == 512, "an 8 x 8 x 8 block");
        const auto started = std::chrono::steady_clock::now();
        run(simulation, fluids, 0.1f);
        check(fluids.gpuAvailable(), "a headless GPU device simulates the liquid");
        check(fluids.lastReport().has_value(), "the GPU reported back");
        std::cout << "pour: " << fluid->particleCount() << " particles after 0.1 s, report says "
                  << fluids.lastReport()->particles << "\n";
        check(fluid->particleCount() == 512 && fluids.lastReport()->particles == 512, "GPU particles appear, all of them");
        check(!fluids.lastColliders().empty(), "the floor is sent as a collider");
        {
            std::vector<york::render::FluidDraw> draws;
            fluids.build(draws);
            check(draws.size() == 1 && draws.front().run == 0, "the Fluid is drawn from its GPU run");
            check(std::abs(draws.front().radius - fluid->particleSize()) < 1e-6f, "the drawn radius is ParticleSize");
        }
        run(simulation, fluids, 0.6f);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        float volume = 0.0f;
        bool upward = true, onFloor = true;
        for (const FluidImpact &impact : impacts) {
            volume += impact.volume;
            upward = upward && impact.normal.y > 0.8f && impact.speed > 0.0f;
            onFloor = onFloor && impact.hit == floor;
        }
        std::cout << "impacts: " << impacts.size() << " events, " << volume * 1e6f << " ml (poured "
                  << 512.0f * FluidInstance::kParticleVolume * 1e6f << " ml), " << seconds << " s wall\n";
        check(!impacts.empty(), "Impacted fires when the liquid lands");
        check(upward, "floor impacts face up with a speed");
        check(onFloor, "Impacted's hit is the floor Part");
        // A 4.5 cm block spreads to a pool a few millimetres deep: thinner
        // than a particle, it leaves the solver for the layer.
        run(simulation, fluids, 3.0f);
        check(fluids.lastSurfaceReport().has_value(), "the surface layer reported back");
        const double pooled = fluids.lastSurfaceReport()->volume[0];
        std::cout << "pool: " << pooled * 1e6 << " ml in the layer, " << fluid->particleCount() << " particles left\n";
        check(pooled > 0.5 * 512.0 * FluidInstance::kParticleVolume, "the spread pour lies in the surface layer");
        std::vector<york::render::FluidDraw> draws;
        fluids.build(draws);
        check(draws.size() == 1 && draws.front().run == 0, "the Fluid keeps its slot (its pool's look) while it pools");

        // Clear empties it on the GPU, its pool too.
        fluid->clear();
        run(simulation, fluids, 0.2f);
        check(fluid->particleCount() == 0 && fluids.lastReport()->particles == 0, "Clear removes the liquid");
        check(fluids.lastSurfaceReport()->volume[0] == 0.0 && fluids.lastSurfaceReport()->residue[0] == 0.0,
              "Clear removes its pool and residue");
        check(!fluids.slotOf(*fluid).has_value(), "a cleared Fluid gives its slot back");
        connection.disconnect();
    }

    // Blood striking a MeshPart with staining on stains it in its colour.
    void testStainsMeshPart() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        auto shirt = std::make_unique<MeshPartInstance>(york::render::MeshId{}, "Shirt");
        shirt->setSize({0.6f, 0.2f, 0.6f});
        shirt->setPosition({0.0f, 0.0f, 0.0f});
        shirt->setBodyMode(BodyMode::Static);
        shirt->setStainResolution(256);
        MeshPartInstance *mesh = shirt.get();
        world.addChild(std::move(shirt));
        FluidInstance *fluid = addFluid(world, "Blood");
        Instance *hit = nullptr;
        auto connection = fluid->Impacted.connect([&hit](const FluidImpact &impact) {
            if (impact.hit != nullptr) hit = impact.hit;
        });
        fluid->emit({0.0f, 0.3f, 0.0f}, {0.0f, -2.0f, 0.0f}, 3.0e-6f, 0.1f);
        run(simulation, fluids, 0.5f);
        const auto stains = mesh->pendingStains();
        std::cout << "mesh stains: " << stains.size() << " pending\n";
        check(hit == mesh, "Impacted reports the MeshPart");
        check(!stains.empty(), "an impact stains a MeshPart with staining on");
        const glm::vec3 blood = fluid->effectiveMaterial()->stainColor();
        check(glm::length(stains.front().color - blood) < 1e-4f && stains.front().wetness == 1.0f,
              "the stain is the liquid's colour, wet");
        check(fluid->wallRuns().size() == 0, "a MeshPart is stained, not given a wall run");

        // With Stains off it is not.
        const std::size_t before = mesh->pendingStains().size();
        fluid->setStainsEnabled(false);
        fluid->emit({0.1f, 0.3f, 0.0f}, {0.0f, -2.0f, 0.0f}, 3.0e-6f, 0.1f);
        run(simulation, fluids, 0.5f);
        check(mesh->pendingStains().size() == before, "Stains off leaves the MeshPart clean");
        connection.disconnect();
    }

    // A skinned MeshPart: a 0.3 x 0.5 x 0.3 m block of skin on a root bone at the
    // origin and another above it on its child. Each bone's skin is a hull the
    // liquid collides with; the rig's own box (bigger, FluidCollide off) is not.
    MeshPartInstance *addSkinnedBlock(World &world, const float slope) {
        york::types::SkinData skin;
        skin.name = "Limb";
        skin.joints.resize(2);
        skin.joints[0].name = "Root";
        skin.joints[0].rotation = glm::angleAxis(slope, glm::vec3{0, 0, 1});
        skin.joints[1].name = "Tip";
        skin.joints[1].parent = 0;
        skin.joints[1].translation = {0.0f, 2.0f, 0.0f};
        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(skin);
        for (int joint = 0; joint < 2; ++joint)
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 p{(corner & 1 ? 0.15f : -0.15f), (corner & 2 ? 0.25f : -0.25f), (corner & 4 ? 0.15f : -0.15f)};
                source->vertices.push_back(york::types::Vertex{p, {0, 1, 0}, {0, 0}, {1, 0, 0, 1}});
                source->influences.push_back({.joints = {static_cast<std::uint32_t>(joint), 0, 0, 0}, .weights = {1, 0, 0, 0}});
            }
        auto mesh = std::make_unique<MeshPartInstance>(york::render::MeshId{1}, "Limb");
        mesh->setSkin(source);
        mesh->setColliders({});
        mesh->setBodyMode(BodyMode::Static);
        MeshPartInstance *raw = mesh.get();
        world.addChild(std::move(mesh));
        return raw;
    }

    // Liquid meets the skin of a skinned MeshPart, not the shapes of the rig under
    // it: it lands on the hull's top (not the bigger box's), the part is what
    // Impacted names, it stains as the liquid dries (water goes, blood clots),
    // and liquid running down the slope leaves a trail of stains.
    void testSkinCollision() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        MeshPartInstance *skin = addSkinnedBlock(world, 0.0f);
        const auto &hulls = skin->boneHulls();
        check(hulls.size() == 2 && hulls[0].planes.size() == 26, "each bone's skin has a 26-plane hull");
        // The rig: a box twice as tall, which the liquid must not meet.
        Part *rig = addBox(world, {0.0f, 0.0f, 0.0f}, {0.6f, 0.8f, 0.6f}, BodyMode::Static);
        rig->setFluidCollide(false);
        FluidInstance *fluid = addFluid(world, "Blood");
        float landedY = -1.0f;
        Instance *hit = nullptr;
        auto connection = fluid->Impacted.connect([&](const FluidImpact &impact) {
            if (impact.hit != nullptr) { hit = impact.hit; landedY = impact.position.y; }
        });
        fluid->emit({0.0f, 0.6f, 0.0f}, {0.0f, -2.0f, 0.0f}, 3.0e-6f, 0.1f);
        run(simulation, fluids, 0.6f);
        std::cout << "skin: landed at y " << landedY << "; " << skin->pendingStains().size() << " stains pending\n";
        check(hit == skin, "Impacted names the skinned MeshPart");
        check(std::abs(landedY - 0.25f) < 0.03f, "the blood landed on the skin's top, not the rig box's");
        check(!skin->pendingStains().empty(), "the skin is stained");
        const york::render::StainImpact blood = skin->pendingStains().front();
        check(blood.residue == 1.0f && blood.clot > 0.3f && blood.dryRate < 0.01f, "blood stays and clots, slowly");
        // Water: leaves nothing once dry, quicker.
        std::vector<york::render::StainImpact> taken;
        skin->takeStains(taken);
        FluidInstance *water = addFluid(world, "Water");
        water->emit({0.0f, 0.6f, 0.0f}, {0.0f, -2.0f, 0.0f}, 3.0e-6f, 0.1f);
        run(simulation, fluids, 0.6f);
        check(!skin->pendingStains().empty(), "water stains the skin");
        const york::render::StainImpact wet = skin->pendingStains().front();
        check(wet.residue == 0.0f && wet.clot == 0.0f && wet.dryRate > blood.dryRate, "water dries off sooner and leaves nothing");
        connection.disconnect();
    }

    // Blood trickling down a tilted block leaves a trail of stains, and the
    // volume the trail took is gone from the blood.
    void testSkinTrail() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        MeshPartInstance *skin = addSkinnedBlock(world, 0.7f);
        skin->setFluidCollide(false);
        FluidInstance *fluid = addFluid(world, "Blood");
        // Drops, 1.5 cm apart in a line along the slope's top, falling onto it.
        for (int i = 0; i < 6; ++i)
            fluid->emit({0.12f + 0.02f * static_cast<float>(i), 0.55f, 0.0f}, {0.0f, -1.0f, 0.0f}, 4.0e-7f, 0.0f);
        float low = 1.0e9f, high = -1.0e9f;
        std::size_t stains = 0;
        for (int step = 0; step < 90; ++step) {
            run(simulation, fluids, 1.0f / 60.0f);
            std::vector<york::render::StainImpact> taken;
            skin->takeStains(taken);
            for (const auto &stain : taken) {
                ++stains;
                low = std::min(low, stain.localPoint.y);
                high = std::max(high, stain.localPoint.y);
            }
        }
        std::cout << "skin trail: " << stains << " stains spanning " << (high - low) << " m along the block\n";
        check(stains > 12, "a sliding trickle leaves a trail of stains");
        check(high - low > 0.1f, "the trail runs down the slope");
    }

    // A removed Fluid's liquid goes, and its slot is reused by another.
    void testSlots() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        addBox(world, {0.0f, -0.5f, 0.0f}, {2.0f, 1.0f, 2.0f}, BodyMode::Static);
        FluidInstance *water = addFluid(world, "Water");
        FluidInstance *honey = addFluid(world, "Honey");
        // Still falling when counted (a blob settled on the floor thins
        // into the surface layer).
        water->emit({0.0f, 0.8f, 0.0f}, {}, 100.0f * FluidInstance::kParticleVolume, 0.0f);
        honey->emit({0.3f, 0.8f, 0.0f}, {}, 50.0f * FluidInstance::kParticleVolume, 0.0f);
        run(simulation, fluids, 0.1f);
        check(fluids.slotOf(*water) == 0u && fluids.slotOf(*honey) == 1u, "each Fluid has its own material slot");
        check(fluids.lastReport()->materials[0].count == 100 && fluids.lastReport()->materials[1].count == 50,
              "each slot holds its Fluid's particles");
        water->destroy();
        run(simulation, fluids, 0.1f);
        check(fluids.lastReport()->materials[0].count == 0 && fluids.lastReport()->materials[1].count == 50,
              "a removed Fluid's liquid goes with it");
        std::cout << "slots: ok\n";
    }


    // Spray thrown at a wall: in flight it is counted and drawn, where it
    // strikes it fires Impacted on the wall and runs down it (the finest
    // droplets, slowed by the air, fall short onto the floor). The Fluid
    // keeps its slot while its liquid lies on the wall and floor, and gives
    // it back once cleared.
    void testSprayStrikesWall() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        Part *wall = addBox(world, {0.6f, 1.0f, 0.0f}, {0.1f, 2.0f, 1.0f}, BodyMode::Static);
        Part *floor = addBox(world, {0.0f, -0.5f, 0.0f}, {2.0f, 1.0f, 2.0f}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world, "Blood");
        float volume = 0.0f, wallVolume = 0.0f;
        int impacts = 0;
        bool facing = true;
        auto connection = fluid->Impacted.connect([&](const FluidImpact &impact) {
            volume += impact.volume;
            ++impacts;
            if (impact.hit == wall) {
                wallVolume += impact.volume;
                facing = facing && impact.normal.x < -0.9f;
            } else {
                facing = facing && impact.hit == floor && impact.normal.y > 0.9f;
            }
        });
        const float thrown = 4.0e-7f;
        const int droplets = fluid->emitSpray({0.0f, 1.0f, 0.0f}, {5.0f, 0.3f, 0.0f}, thrown, 0.2f, 0.0003f, 0.0015f);
        check(droplets > 100, "EmitSpray makes droplets (" + std::to_string(droplets) + ")");
        check(fluid->sprayCount() == droplets, "droplets count as in flight at once");
        run(simulation, fluids, 1.0f / 30.0f);
        check(fluids.slotOf(*fluid).has_value(), "spray alone holds a slot");
        {
            std::vector<york::render::FluidDraw> draws;
            fluids.build(draws);
            check(draws.size() == 1 && draws.front().spray && draws.front().run == 0, "the spray is drawn from its run");
        }
        run(simulation, fluids, 1.0f);
        std::cout << "spray: " << droplets << " droplets, " << impacts << " impacts, "
                  << volume / thrown * 100.0f << "% of the volume (" << wallVolume / thrown * 100.0f
                  << "% on the wall); wall runs " << fluid->wallRuns().size() << "\n";
        check(impacts > 0, "spray striking a wall fires Impacted");
        check(facing, "spray impacts face the spray (the wall's face, the floor's top)");
        check(wallVolume > 0.8f * thrown, "most of the spray reaches the wall");
        check(volume > 0.95f * thrown, "the impacts carry the spray's volume");
        check(fluid->wallRuns().size() > 0, "spray on the wall becomes wall runs");
        check(fluid->sprayCount() == 0 && fluids.lastReport()->sprayDrops == 0, "no droplet is left in flight");
        check(fluids.slotOf(*fluid).has_value(), "the Fluid keeps its slot while its liquid lies about");
        fluid->clear();
        run(simulation, fluids, 0.2f);
        check(fluid->wallRuns().size() == 0, "Clear takes its wall runs");
        check(!fluids.slotOf(*fluid).has_value(), "a cleared Fluid gives its slot back");
        connection.disconnect();
    }

    // Positions (xyz, mass) and velocities (xyz, J) of the standalone
    // liquid's live particles.
    struct Downloaded {
        std::vector<glm::vec4> positions, velocities;
    };
    Downloaded download(FluidSystem &fluids) {
        Downloaded out;
        gpu::LiquidWorld *liquid = fluids.standaloneLiquid();
        york::compute::Context *context = fluids.standaloneContext();
        if (liquid == nullptr || context == nullptr || !fluids.lastReport()) return out;
        const uint32_t count = fluids.lastReport()->particles;
        if (count == 0) return out;
        const vk::DeviceSize bytes = count * sizeof(glm::vec4);
        york::compute::Buffer positions{context->device(), bytes, york::compute::Memory::Readback};
        york::compute::Buffer velocities{context->device(), bytes, york::compute::Memory::Readback};
        context->submitAndWait([&](const vk::CommandBuffer commands) {
            context->copy(commands, liquid->solver().positions(), positions, bytes);
            context->copy(commands, liquid->solver().velocities(), velocities, bytes);
        });
        out.positions.resize(count);
        out.velocities.resize(count);
        std::memcpy(out.positions.data(), positions.mapped(), bytes);
        std::memcpy(out.velocities.data(), velocities.mapped(), bytes);
        return out;
    }

    // A thin stream of a liquid poured from 0.8 m onto a pedestal's top
    // splats, spreads a little and stays: it neither bursts outward on
    // landing nor skates off the edges.
    void testStreamLandsAndStays(const std::string_view preset, const float mustStay) {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        addBox(world, {0.0f, -0.5f, 0.0f}, {6.0f, 1.0f, 6.0f}, BodyMode::Static);
        // A 0.5 m pedestal, its top 0.4 m square.
        constexpr float kTop = 0.5f, kHalf = 0.2f;
        addBox(world, {0.0f, kTop * 0.5f, 0.0f}, {2.0f * kHalf, kTop, 2.0f * kHalf}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world, preset);
        fluid->setMaxParticles(30000);
        fluid->setStainsEnabled(false);
        // The showcase's pour: 9 mm across, 0.12 l/s, leaving at 0.5 m/s.
        fluid->emitStream({0.0f, kTop + 0.8f, 0.0f}, {0.0f, -0.5f, 0.0f}, 0.009f, 1.2e-4f, 3.0f);
        float fastest = 0.0f;
        for (int step = 0; step < 30; ++step) {
            run(simulation, fluids, 0.1f);
            if (fluids.lastReport()) fastest = std::max(fastest, fluids.lastReport()->maxSpeed);
        }
        // Settled: 2 s after the pour ends.
        run(simulation, fluids, 2.0f);
        const Downloaded state = download(fluids);
        const auto count = static_cast<int>(state.positions.size());
        int onTop = 0, sliding = 0;
        float minJ = 2.0f;
        for (int i = 0; i < count; ++i) {
            const glm::vec3 x{state.positions[i]};
            const glm::vec3 v{state.velocities[i]};
            minJ = std::min(minJ, state.velocities[i].w);
            if (std::abs(x.x) <= kHalf + 0.01f && std::abs(x.z) <= kHalf + 0.01f && x.y >= kTop - 0.01f) ++onTop;
            if (glm::length(glm::vec2{v.x, v.z}) > 0.5f) ++sliding;
        }
        std::cout << preset << " stream onto a pedestal: " << count << " particles, " << onTop << " on top ("
                  << (count > 0 ? 100.0f * static_cast<float>(onTop) / static_cast<float>(count) : 0.0f)
                  << " %), " << sliding << " sliding over 0.5 m/s, fastest during the pour " << fastest
                  << " m/s, settled min J " << minJ << "\n";
        // What settled thinner than a particle is in the surface layer: on
        // the pedestal's top (its bed there), or anywhere.
        double layerTop = 0.0, layerAll = 0.0;
        if (gpu::LiquidWorld *liquid = fluids.standaloneLiquid()) {
            const auto cells = liquid->surface().download(0);
            const gpu::SurfaceLayer::Placement &p = liquid->surface().placements()[0];
            const double area = static_cast<double>(p.cellSize) * p.cellSize;
            for (uint32_t j = 0; j < p.size; ++j)
                for (uint32_t i = 0; i < p.size; ++i) {
                    const auto &cell = cells[j * p.size + i];
                    if (cell.depth <= 0.0) continue;
                    layerAll += cell.depth * area;
                    if (std::abs(cell.bed - kTop) < 0.01f) layerTop += cell.depth * area;
                }
        }
        const double particle = FluidInstance::kParticleVolume;
        const double total = count * particle + layerAll;
        const double stayed = onTop * particle + layerTop;
        std::cout << preset << ": " << layerAll * 1e6 << " ml in the surface layer, " << layerTop * 1e6
                  << " ml of it on the pedestal; " << 100.0 * stayed / std::max(total, 1e-12) << " % stayed\n";
        // 3 s of 4-particle disks every 7.5 mm at 0.5 m/s.
        check(total > 700.0 * particle, std::string{preset} + ": the stream was poured");
        // Free fall from 0.8 m at 0.5 m/s lands at ~4 m/s: nothing should go faster.
        check(fastest < 6.0f, std::string{preset} + ": landing does not fling liquid faster than it fell");
        check(stayed >= mustStay * total, std::string{preset} + ": the liquid stays on the pedestal");
        check(sliding == 0, std::string{preset} + ": settled liquid does not skate");
    }

    // A settled film too thin for the grid (one particle deep) is handed to
    // the surface layer, Stains on or off: its volume is kept as a pool and
    // the particles leave the solver. A deep pool is not absorbed.
    void testSettledFilmBecomesPuddle() {
        const auto setUp = [](World &world) {
            addBox(world, {0.0f, -0.5f, 0.0f}, {2.0f, 1.0f, 2.0f}, BodyMode::Static);
        };
        const float spacing = FluidInstance::kSpacing;
        // A film one particle deep, 12 x 12 particles, resting on the floor.
        const glm::vec3 film{12.0f * spacing, spacing, 12.0f * spacing};
        for (const bool stains : {true, false}) {
            World world;
            Simulation simulation{world, kTicks};
            FluidSystem fluids{world, simulation};
            setUp(world);
            FluidInstance *fluid = addFluid(world, "Blood");
            fluid->setStainsEnabled(stains);
            const int added = fluid->emitBox(PFrame{.position = {0.0f, 0.5f * spacing, 0.0f}}, film, {});
            run(simulation, fluids, 1.5f);
            const gpu::LiquidWorld *liquid = fluids.standaloneLiquid();
            check(liquid != nullptr && fluids.lastSurfaceReport().has_value(), "the surface layer stepped");
            const double pooled = fluids.lastSurfaceReport()->volume[0];
            const double gone = liquid->surface().evaporatedTotal()[0] + liquid->surface().soakedTotal()[0];
            const double poured = static_cast<double>(added) * FluidInstance::kParticleVolume;
            const int left = static_cast<int>(fluids.lastReport()->particles);
            std::cout << "settled film (Stains " << (stains ? "on" : "off") << "): " << added << " particles -> " << left
                      << " left, the layer holds " << pooled * 1e6 << " ml (and " << gone * 1e6
                      << " ml evaporated or soaked in) of " << poured * 1e6 << " ml\n";
            check(left <= added / 20, "a settled film leaves the solver");
            const double kept = pooled + gone + static_cast<double>(left) * FluidInstance::kParticleVolume;
            check(std::abs(kept - poured) <= 0.02 * poured, "the film's volume is kept in the layer");
        }
        // A pool 6 particles deep in a basin keeps its liquid.
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        setUp(world);
        const float inner = 6.0f * spacing;
        for (const glm::vec3 side : {glm::vec3{1, 0, 0}, glm::vec3{-1, 0, 0}, glm::vec3{0, 0, 1}, glm::vec3{0, 0, -1}}) {
            const glm::vec3 size = side.x != 0.0f ? glm::vec3{0.05f, 0.1f, 0.2f} : glm::vec3{0.2f, 0.1f, 0.05f};
            addBox(world, side * (inner + 0.025f) + glm::vec3{0.0f, 0.05f, 0.0f}, size, BodyMode::Static);
        }
        FluidInstance *fluid = addFluid(world, "Blood");
        const int added = fluid->emitBox(PFrame{.position = {0.0f, 3.0f * spacing, 0.0f}},
                                         glm::vec3{12.0f * spacing, 6.0f * spacing, 12.0f * spacing}, {});
        run(simulation, fluids, 1.5f);
        const int left = static_cast<int>(fluids.lastReport()->particles);
        std::cout << "deep pool: " << added << " particles -> " << left << " left\n";
        check(left >= added * 9 / 10, "a pool the grid resolves stays liquid");
    }

    // Where every litre poured has gone, as the engine sees it: particles,
    // the surface layer (and what it spilled, gathered toward a particle),
    // wall runs and what they drained, evaporated and soaked away (m^3).
    struct Ledger {
        double particles{0.0}, layer{0.0}, spill{0.0}, walls{0.0}, drains{0.0}, gone{0.0}, lost{0.0};
        [[nodiscard]] double total() const { return particles + layer + spill + walls + drains + gone + lost; }
    };
    Ledger ledger(FluidSystem &fluids, FluidInstance &fluid) {
        // The newest step's reports taken first, so every entry is of the
        // same moment.
        fluids.update(0.0f);
        Ledger out;
        out.particles = static_cast<double>(fluids.lastReport() ? fluids.lastReport()->particles : 0) *
                        FluidInstance::kParticleVolume;
        // A report counts the particles alive as its frame began: those its
        // frame absorbed as films are in its impacts too (and gone next frame).
        if (fluids.lastReport())
            for (const gpu::Impact &impact : fluids.lastReport()->impacts)
                if (impact.absorbed == gpu::Impact::kFilm) out.particles -= impact.volume;
        if (const auto &surface = fluids.lastSurfaceReport()) {
            for (std::size_t m = 0; m < surface->volume.size(); ++m) out.layer += surface->volume[m];
            out.lost = surface->lost;
        }
        if (gpu::LiquidWorld *liquid = fluids.standaloneLiquid()) {
            out.spill = liquid->spillReservoir();
            for (std::size_t m = 0; m < 15; ++m)
                out.gone += liquid->surface().evaporatedTotal()[m] + liquid->surface().soakedTotal()[m];
        }
        out.walls = fluid.wallRuns().liquidVolume();
        out.gone += fluid.wallRuns().evaporated();
        out.drains = fluids.pendingDrains();
        return out;
    }

    // Oil (it never evaporates) dropped as a block onto a pedestal: it lands,
    // spreads into a pool, overflows the top's edges (the layer spills it
    // back into the solver as drops), runs down the sides (wall runs,
    // draining to the floor) and pools on the floor. Every millilitre is
    // accounted for at every stage, to 0.5 %.
    void testVolumeConserved() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        addBox(world, {0.0f, -0.5f, 0.0f}, {6.0f, 1.0f, 6.0f}, BodyMode::Static);
        constexpr float kTop = 0.4f, kHalf = 0.2f;
        addBox(world, {0.0f, kTop * 0.5f, 0.0f}, {2.0f * kHalf, kTop, 2.0f * kHalf}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world, "Oil");
        fluid->setMaxParticles(30000);
        fluid->setSprayBreakup(false);
        const int added = fluid->emitBox(PFrame{.position = {0.0f, kTop + 0.05f, 0.0f}}, glm::vec3{0.3f, 0.03f, 0.3f}, {});
        const double poured = static_cast<double>(added) * FluidInstance::kParticleVolume;
        double worst = 0.0;
        Ledger last;
        for (int second = 1; second <= 10; ++second) {
            run(simulation, fluids, 1.0f);
            last = ledger(fluids, *fluid);
            const double error = std::abs(last.total() - poured) / poured;
            worst = std::max(worst, error);
            std::cout << "ledger " << second << " s: particles " << last.particles * 1e6 << ", layer "
                      << last.layer * 1e6 << ", spilling " << last.spill * 1e6 << ", walls " << last.walls * 1e6
                      << ", draining " << last.drains * 1e6 << ", gone " << last.gone * 1e6 << ", lost "
                      << last.lost * 1e6 << " ml of " << poured * 1e6 << " (" << error * 100.0 << " %)\n";
        }
        const auto &surface = fluids.lastSurfaceReport();
        check(surface.has_value() && surface->hasBounds && surface->boundsMin.y < 0.01f,
              "the overflow reaches the floor and pools there");
        check(last.layer > 0.9 * poured, "the oil ends up pooled");
        check(last.gone == 0.0, "oil does not evaporate");
        check(worst < 0.005, "the liquid's volume is conserved to 0.5 % (" + std::to_string(worst * 100.0) + " %)");
    }

    // Liquid poured onto open water joins it: the solver takes the liquid that
    // goes under the surface, the WaterBody's height field receives exactly
    // that, and nothing is lost or made (the field's own ledger balances).
    void testPourIntoWater() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        WaterSystem waters{world, simulation};
        fluids.setWater(
            [&waters] {
                std::vector<gpu::StepParams::Water> regions;
                for (const WaterBodyInstance::Plane &plane : waters.regions())
                    regions.push_back({.min = plane.min, .max = plane.max, .level = plane.level,
                                       .slopeX = plane.slopeX, .slopeZ = plane.slopeZ});
                return regions;
            },
            [&waters](const glm::vec3 position, const std::uint64_t units) { waters.absorb(position, units); });
        addBox(world, {0.0f, -2.5f, 0.0f}, {8.0f, 1.0f, 8.0f}, BodyMode::Static); // the sea floor, 2 m down
        auto made = std::make_unique<WaterBodyInstance>();
        WaterBodyInstance *pond = made.get();
        pond->setPosition({0.0f, -0.75f, 0.0f});
        pond->setSize({6.0f, 1.5f, 6.0f});
        pond->setWindSpeed(0.0f);
        pond->setFlow(true);
        pond->setCellSize(0.25f);
        world.addChild(std::move(made));
        simulation.step(); // the field exists
        check(pond->field() != nullptr, "the pond has a field");
        const double before = pond->field()->volume();
        FluidInstance *fluid = addFluid(world, "Water");
        fluid->setMaxParticles(30000);
        const int added = fluid->emitBox(PFrame{.position = {0.0f, 0.6f, 0.0f}}, glm::vec3{0.3f, 0.2f, 0.3f}, {0.0f, -2.0f, 0.0f});
        const double poured = static_cast<double>(added) * FluidInstance::kParticleVolume;
        Ledger last;
        for (int second = 1; second <= 8; ++second) {
            run(simulation, fluids, 1.0f);
            last = ledger(fluids, *fluid);
        }
        const double inWater = pond->field()->volume() - before;
        std::cout << "pour into water: poured " << poured * 1e6 << " ml, the pond took " << pond->taken() * 1e6
                  << " ml (field +" << inWater * 1e6 << " ml), solver still holds " << last.total() * 1e6 << " ml\n";
        check(pond->taken() > 0.97 * poured, "most of the pour joined the water");
        check(std::abs(pond->taken() + last.total() - poured) < 0.005 * poured,
              "the pour is in the water or still the solver's, none lost or made");
        check(std::abs(inWater - pond->taken()) < 2.0e-9, "the field holds what the pond took, to a unit");
        check(std::abs(pond->field()->volume() - (pond->field()->initialVolume() + pond->field()->ledger())) < 1.0e-12,
              "and its volume still balances exactly");
        check(last.layer < 0.02 * poured, "none of it ran to the floor under the water");
    }

    // A body dropped into water throws up spray taken from the water itself;
    // the spray falls back in; the pond's volume (field) only ever moves by
    // what left as spray and what came back, to the unit.
    void testSplashIntoWater() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        WaterSystem waters{world, simulation};
        fluids.setWater(
            [&waters] {
                std::vector<gpu::StepParams::Water> regions;
                for (const WaterBodyInstance::Plane &plane : waters.regions())
                    regions.push_back({.min = plane.min, .max = plane.max, .level = plane.level,
                                       .slopeX = plane.slopeX, .slopeZ = plane.slopeZ});
                return regions;
            },
            [&waters](const glm::vec3 position, const std::uint64_t units) { waters.absorb(position, units); });
        addBox(world, {0.0f, -2.5f, 0.0f}, {8.0f, 1.0f, 8.0f}, BodyMode::Static);
        auto made = std::make_unique<WaterBodyInstance>();
        WaterBodyInstance *pond = made.get();
        pond->setPosition({0.0f, -0.75f, 0.0f});
        pond->setSize({6.0f, 1.5f, 6.0f});
        pond->setWindSpeed(0.0f);
        pond->setFlow(true);
        pond->setCellSize(0.25f);
        world.addChild(std::move(made));
        simulation.step();
        const double before = pond->field()->volume();
        addBox(world, {0.0f, 3.0f, 0.0f}, {0.8f, 0.8f, 0.8f}, BodyMode::Dynamic); // ~7.7 m/s at the surface
        for (int second = 1; second <= 8; ++second) run(simulation, fluids, 1.0f);
        const double out = waters.splashed();
        const double back = pond->taken();
        const double net = pond->field()->volume() - before;
        std::cout << "splash: " << out * 1e6 << " ml thrown up, " << back * 1e6 << " ml came back, pond net " << net * 1e6
                  << " ml\n";
        check(out > 1.0e-5, "a body hitting the water threw up spray");
        check(std::abs(net - (back - out)) < 1.0e-5 * out + 2.0e-9, "the pond's volume moved by what left and what came back, to a unit");
        check(back <= out * 1.001, "no more came back than went up");
        check(back >= out * 0.999, "all of the spray fell back into the pond (none stranded on the body or the floor)");
        check(std::abs(pond->field()->volume() - (pond->field()->initialVolume() + pond->field()->ledger())) < 1.0e-12,
              "and it balances exactly");
    }

    // The showcase's pour (1.45 l of water from 0.8 m onto a 0.8 m square
    // pedestal, 1 m up) settles into one smooth pool on its top: one
    // connected piece with no dry holes in it, not the rings and filaments
    // of particles a film one particle deep makes.
    void testPedestalPool() {
        World world;
        Simulation simulation{world, kTicks};
        FluidSystem fluids{world, simulation};
        addBox(world, {0.0f, -0.5f, 0.0f}, {6.0f, 1.0f, 6.0f}, BodyMode::Static);
        constexpr float kTop = 1.0f, kHalf = 0.4f;
        addBox(world, {0.0f, kTop * 0.5f, 0.0f}, {2.0f * kHalf, kTop, 2.0f * kHalf}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world, "Water");
        fluid->setMaxParticles(40000);
        fluid->setStainsEnabled(false);
        fluid->emitStream({0.0f, kTop + 0.8f, 0.0f}, {0.0f, -0.5f, 0.0f}, 0.011f, 2.3e-4f, 6.3f);
        run(simulation, fluids, 10.0f);
        gpu::LiquidWorld *liquid = fluids.standaloneLiquid();
        check(liquid != nullptr, "the liquid ran on the GPU");
        const auto cells = liquid->surface().download(0);
        const gpu::SurfaceLayer::Placement &p = liquid->surface().placements()[0];
        // The top's cells: wet (liquid on the top's bed) or dry.
        const int n = static_cast<int>(p.size);
        std::vector<int> state(cells.size(), -1); // -1 not on the top, 0 dry, 1 wet
        int top = 0, wet = 0;
        double onTop = 0.0;
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                const glm::vec2 c = p.origin + (glm::vec2{static_cast<float>(i), static_cast<float>(j)} + 0.5f) * p.cellSize;
                if (std::abs(c.x) >= kHalf || std::abs(c.y) >= kHalf) continue;
                const auto &cell = cells[j * n + i];
                const bool isWet = cell.depth > 1.0e-5 && std::abs(cell.bed - kTop) < 0.01f;
                state[j * n + i] = isWet ? 1 : 0;
                ++top;
                wet += isWet ? 1 : 0;
                if (isWet) onTop += cell.depth * p.cellSize * p.cellSize;
            }
        // Flood fill: wet pieces, and dry cells reached from the top's rim
        // (a dry cell they cannot reach is a hole in the pool).
        const auto flood = [&](const int from, const int value, std::vector<char> &seen) {
            std::vector<int> stack{from};
            seen[from] = 1;
            while (!stack.empty()) {
                const int at = stack.back();
                stack.pop_back();
                const int x = at % n, y = at / n;
                const int dx[4]{1, -1, 0, 0}, dy[4]{0, 0, 1, -1};
                for (int k = 0; k < 4; ++k) {
                    const int a = x + dx[k], b = y + dy[k];
                    if (a < 0 || b < 0 || a >= n || b >= n) continue;
                    const int next = b * n + a;
                    if (!seen[next] && state[next] == value) {
                        seen[next] = 1;
                        stack.push_back(next);
                    }
                }
            }
        };
        std::vector<char> seen(cells.size(), 0);
        int pieces = 0;
        for (std::size_t i = 0; i < cells.size(); ++i)
            if (state[i] == 1 && !seen[i]) {
                ++pieces;
                flood(static_cast<int>(i), 1, seen);
            }
        std::vector<char> outside(cells.size(), 0);
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                const int at = j * n + i;
                if (state[at] != 0 || outside[at]) continue;
                // A dry top cell next to the rim (off the top).
                bool rim = false;
                const int dx[4]{1, -1, 0, 0}, dy[4]{0, 0, 1, -1};
                for (int k = 0; k < 4; ++k) {
                    const int a = i + dx[k], b = j + dy[k];
                    rim = rim || a < 0 || b < 0 || a >= n || b >= n || state[b * n + a] == -1;
                }
                if (rim) flood(at, 0, outside);
            }
        int holes = 0;
        for (std::size_t i = 0; i < cells.size(); ++i) holes += state[i] == 0 && !outside[i] ? 1 : 0;
        std::cout << "pedestal pool: " << wet << " of " << top << " top cells wet ("
                  << 100.0 * wet / std::max(top, 1) << " %), " << pieces << " piece(s), " << holes
                  << " dry cells inside it, " << onTop * 1e3 << " l on the top, " << fluid->particleCount()
                  << " particles left\n";
        check(pieces == 1, "the pour lies on the top as one pool");
        check(holes == 0, "the pool has no dry holes (no ring)");
        check(wet >= top / 2, "the pool covers most of the top");
    }

    // ---- Drawn by an Engine's renderer ------------------------------------------

    // Pixels of a capture that differ from `empty` (the same view with no
    // liquid): the liquid on screen.
    int liquidPixels(const CameraCapture &frame, const CameraCapture &empty) {
        int count = 0;
        for (std::size_t i = 0; i + 3 < frame.rgba.size(); i += 4) {
            int difference = 0;
            for (std::size_t c = 0; c < 3; ++c)
                difference = std::max(difference, std::abs(int{frame.rgba[i + c]} - int{empty.rgba[i + c]}));
            if (difference > 24) ++count;
        }
        return count;
    }


    // Spray alone (no bulk particle anywhere) is drawn: a mist thrown across
    // the view shows in the frames it flies through.
    void testRenderedSprayAlone() {
        Engine engine{EngineConfig{.windowWidth = 160, .windowHeight = 90, .windowVisible = false, .offscreen = true}};
        engine.initialize();
        const std::string setup = engine.scripting().execute(R"luau(
            local floor = Instance.new("Part")
            floor.Shape = "Box"
            floor.BodyMode = "Static"
            floor.Size = Vector3.new(8, 1, 8)
            floor.Position = Vector3.new(0, -0.5, 0)
            floor.Color = Color3.new(0.75, 0.75, 0.72)
            floor.Parent = game.World
            game.Camera.PFrame = PFrame.new(Vector3.new(0, 0.5, 1.2),
                Quaternion.lookAt(vector.normalize(Vector3.new(0, -0.1, -1)), Vector3.new(0, 1, 0)))
        )luau", "rendered_spray_setup");
        check(setup.empty(), "luau: " + setup);
        constexpr uint32_t kWidth = 160, kHeight = 90;
        for (int i = 0; i < 4; ++i) {
            engine.step(1.0f / 60.0f);
            (void)engine.captureCamera(nullptr, kWidth, kHeight);
        }
        const CameraCapture empty = engine.captureCamera(nullptr, kWidth, kHeight);
        const std::string throwSpray = engine.scripting().execute(R"luau(
            local fluid = Instance.new("Fluid")
            fluid.Name = "Mist"
            local material = Instance.new("FluidMaterial")
            material.Preset = "Blood"
            material.Parent = fluid
            fluid.ShutterTime = 0.02
            fluid.Parent = game.World
            fluid:EmitSpray(Vector3.new(-0.4, 0.5, 0), Vector3.new(2.5, 1.5, 0), 2e-5, 0.35, 0.0005, 0.002)
        )luau", "rendered_spray_throw");
        check(throwSpray.empty(), "luau: " + throwSpray);
        int most = 0, framesSeen = 0;
        for (int frame = 0; frame < 30; ++frame) {
            engine.step(1.0f / 60.0f);
            const int pixels = liquidPixels(engine.captureCamera(nullptr, kWidth, kHeight), empty);
            most = std::max(most, pixels);
            if (pixels > 0) ++framesSeen;
        }
        std::cout << "rendered spray alone: seen in " << framesSeen << " of 30 frames, at most " << most << " pixels\n";
        // Millimetre droplets are a fraction of a pixel here (drawn by
        // coverage), so a mist is a scatter of pixels, not a body.
        check(most > 8, "spray alone is drawn");
        check(framesSeen >= 10, "spray in flight is drawn frame after frame");
    }

    // A stream poured for 21 s in front of the camera, drawn every frame by
    // the renderer that steps the GPU liquid: it never vanishes or flickers.
    // The liquid spreads until its bounds reach round the camera (the case
    // that once drew nothing: an unbounded screen footprint). Paced three
    // ways: a render frame per simulated frame; two render frames per
    // simulated frame, the second with nothing new to step (a 120 Hz display
    // on a 60 Hz simulation); and a render frame every second simulated one
    // (30 Hz drawing, the system stepping the undrawn frame itself).
    void testRenderedStreamStaysVisible(const int simFramesPerDraw, const int drawsPerSimFrame, const char *name) {
        Engine engine{EngineConfig{.windowWidth = 160, .windowHeight = 90, .windowVisible = false, .offscreen = true}};
        engine.initialize();
        const std::string setup = engine.scripting().execute(R"luau(
            local floor = Instance.new("Part")
            floor.Shape = "Box"
            floor.BodyMode = "Static"
            floor.Size = Vector3.new(8, 1, 8)
            floor.Position = Vector3.new(0, -0.5, 0)
            floor.Color = Color3.new(0.75, 0.75, 0.72)
            floor.Parent = game.World
            game.Camera.PFrame = PFrame.new(Vector3.new(0, 0.55, 0.95),
                Quaternion.lookAt(vector.normalize(Vector3.new(0, -0.35, -0.95)), Vector3.new(0, 1, 0)))
        )luau", "rendered_stream_setup");
        check(setup.empty(), "luau: " + setup);
        constexpr uint32_t kWidth = 160, kHeight = 90;
        // The empty view, settled.
        for (int i = 0; i < 4; ++i) {
            engine.step(1.0f / 60.0f);
            (void)engine.captureCamera(nullptr, kWidth, kHeight);
        }
        const CameraCapture empty = engine.captureCamera(nullptr, kWidth, kHeight);

        const std::string pour = engine.scripting().execute(R"luau(
            local fluid = Instance.new("Fluid")
            fluid.Name = "Pour"
            local material = Instance.new("FluidMaterial")
            material.Preset = "Blood"
            material.Parent = fluid
            fluid.MaxParticles = 40000
            fluid.CastShadows = false
            fluid.Stains = false
            fluid.Parent = game.World
            fluid:EmitStream(Vector3.new(0, 0.9, 0), Vector3.new(0.15, -1.2, 0), 0.011, 2e-4, 30)
        )luau", "rendered_stream_pour");
        check(pour.empty(), "luau: " + pour);

        constexpr float kSeconds = 21.0f;
        const int simFrames = static_cast<int>(kSeconds * 60.0f);
        int previous = -1, fewest = 1 << 30, drawn = 0;
        for (int frame = 0; frame < simFrames; ++frame) {
            engine.step(1.0f / 60.0f);
            if ((frame + 1) % simFramesPerDraw != 0) continue;
            for (int draw = 0; draw < drawsPerSimFrame; ++draw) {
                const int pixels = liquidPixels(engine.captureCamera(nullptr, kWidth, kHeight), empty);
                const float t = static_cast<float>(frame + 1) / 60.0f;
                // From when the stream has reached the floor in view.
                if (t < 1.0f) continue;
                ++drawn;
                if (pixels < fewest) fewest = pixels;
                if (pixels == 0)
                    throw std::runtime_error(std::string{name} + ": the liquid vanished at " + std::to_string(t) + " s");
                if (previous > 0 && static_cast<float>(pixels) < 0.6f * static_cast<float>(previous))
                    throw std::runtime_error(std::string{name} + ": the liquid flickered at " + std::to_string(t) +
                                             " s (" + std::to_string(previous) + " -> " + std::to_string(pixels) +
                                             " pixels)");
                previous = pixels;
            }
        }
        // The liquid poured: particles, and what has settled into the layer.
        int particles = 0;
        for (const FluidInstance *fluid : engine.fluids().fluids()) particles += fluid->particleCount();
        const auto &surface = engine.fluids().lastSurfaceReport();
        const double pooled = surface ? surface->volume[0] : 0.0;
        const double poured = particles + pooled / FluidInstance::kParticleVolume;
        std::cout << "rendered stream (" << name << "): " << particles << " particles and " << pooled * 1e6
                  << " ml pooled\n";
        check(poured > 8000.0, std::string{name} + ": only " + std::to_string(poured) + " particles' worth poured");
        std::cout << "rendered stream (" << name << "): " << drawn << " frames drawn, at least " << fewest
                  << " liquid pixels in each, last " << previous << "\n";
    }
}

// Wall runs alone: landings on a wall join or start runs, slanted ones
// stretch, what the wall cannot hold runs down to the floor and drains onto
// it (volume kept), water dries away and blood stays, the budget holds.
namespace walls {
    using namespace york::engine::fluid;

    void check(const bool condition, const char *message) {
        if (!condition) throw std::runtime_error(message);
    }

    const glm::vec3 kWall{-1.0f, 0.0f, 0.0f};

    void testJoinAndSpread() {
        WallRuns runs;
        WallRunSettings settings;
        settings.filmThickness = 0.001f;
        settings.spreadTime = 0.5f;
        settings.dryTime = 0.0f;
        runs.setSettings(settings);
        check(!runs.deposit({0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {}, 1.0e-6f, 0), "a floor is not a wall");
        const float drop = 2.0e-7f;
        for (int i = 0; i < 5; ++i)
            check(runs.deposit({0.0f, 1.0f, 0.001f * static_cast<float>(i)}, kWall, {1.0f, 0.0f, 0.0f}, drop, 0),
                  "a wall takes the drop");
        check(runs.size() == 1, "slow drops landing on one spot make one run");
        const float small = runs.runs()[0].radius;
        std::vector<WallDrain> drains;
        for (int i = 0; i < 300; ++i) runs.step(1.0f / 60.0f, drains);
        check(runs.runs()[0].radius > small * 1.5f, "a landing spreads");
        runs.deposit({0.0f, 2.0f, 1.0f}, kWall, {1.0f, 0.0f, 0.0f}, drop, 0);
        check(runs.size() == 2, "a drop landing well away starts its own run");
        runs.deposit({0.0f, 1.0f, 0.0f}, kWall, {1.0f, 0.0f, 0.0f}, drop, 5);
        check(runs.size() == 3, "on another body it is another run");
    }

    void testSlantedSplat() {
        WallRuns runs;
        // At 30 degrees to the wall, 6 m/s, sliding up it: twice as long as wide.
        const glm::vec3 velocity = glm::vec3{std::sin(0.5236f), std::cos(0.5236f), 0.0f} * 6.0f;
        runs.deposit({0.0f, 1.0f, 0.0f}, kWall, velocity, 2.0e-6f, 0);
        const WallRun &run = runs.runs()[0];
        std::cout << "wall splat: elongation " << run.elongation << ", splash " << run.splash << "\n";
        check(std::abs(run.elongation - 2.0f) < 0.05f, "length over width is 1 / sin(angle of impact)");
        check(run.along.y > 0.99f, "it stretches the way the drop was going");
        check(run.splash > 0.3f, "a fast landing splashes");
    }

    void testRunsDownAndDrains() {
        WallRuns runs;
        WallRunSettings settings;
        settings.filmThickness = 0.0008f;
        settings.dryTime = 0.0f;
        settings.runSpeed = 0.35f;
        runs.setSettings(settings);
        // 20 ml thrown 0.4 m up a wall: more than the wall and its streak hold.
        const float thrown = 2.0e-5f;
        runs.deposit({0.0f, 0.4f, 0.0f}, kWall, {1.0f, 0.0f, 0.0f}, thrown, 0, 0.4f);
        std::vector<WallDrain> drains;
        for (int i = 0; i < 60 * 20; ++i) runs.step(1.0f / 60.0f, drains);
        double drained = 0.0;
        bool atFoot = true;
        for (const WallDrain &d : drains) {
            drained += d.volume;
            atFoot = atFoot && std::abs(d.position.y) < 1e-3f && d.position.x < 0.0f;
        }
        const WallRun &run = runs.runs()[0];
        std::cout << "wall run: " << run.runLength << " m down, " << drained * 1e6 << " ml drained, "
                  << runs.liquidVolume() * 1e6 << " ml held of " << thrown * 1e6 << "\n";
        check(std::abs(run.runLength - 0.4f) < 1e-3f, "the run reaches the floor and stops there");
        check(drained > 0.5 * thrown && atFoot, "what the wall cannot hold drains onto the floor at its foot");
        check(std::abs(drained + runs.liquidVolume() - thrown) < 1e-4 * thrown, "draining keeps the volume");
        // With no floor it runs on, at most 1.5 m, and keeps what it has.
        WallRuns free;
        free.setSettings(settings);
        free.deposit({0.0f, 0.4f, 0.0f}, kWall, {1.0f, 0.0f, 0.0f}, thrown, 0);
        drains.clear();
        for (int i = 0; i < 60 * 20; ++i) free.step(1.0f / 60.0f, drains);
        check(drains.empty() && free.runs()[0].runLength <= 1.5f, "with no floor nothing drains");
    }

    void testDriesAndBudget() {
        WallRuns runs;
        WallRunSettings settings;
        settings.dryTime = 2.0f;
        settings.residue = 0.0f;
        settings.maxRuns = 8;
        runs.setSettings(settings);
        for (int i = 0; i < 20; ++i)
            runs.deposit({0.0f, 1.0f, static_cast<float>(i)}, kWall, {}, 1.0e-6f, 0);
        check(runs.size() == 8, "the runs keep to their budget");
        std::vector<WallDrain> drains;
        for (int i = 0; i < 150; ++i) runs.step(1.0f / 60.0f, drains);
        check(runs.size() == 0, "water with no residue dries away");
        check(runs.liquidVolume() == 0.0 && runs.evaporated() > 0.0, "what dried is counted as evaporated");

        settings.residue = 1.0f;
        runs.setSettings(settings);
        runs.deposit({0.0f, 1.0f, 0.0f}, kWall, {}, 1.0e-6f, 0);
        for (int i = 0; i < 150; ++i) runs.step(1.0f / 60.0f, drains);
        check(runs.size() == 1 && runs.dryness(runs.runs()[0]) == 1.0f && runs.liquidVolume() == 0.0,
              "blood dries and stays, holding no liquid");
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string_view{argv[1]} == "--skin-only") {
        try {
            york::render::Device device;
            device.initialize();
        } catch (const std::exception &error) {
            std::cerr << "no headless Vulkan device: " << error.what() << '\n';
            return kSkip;
        }
        try {
            testSkinCollision();
            testSkinTrail();
        } catch (const std::exception &error) {
            std::cerr << "fluid skin test failed: " << error.what() << std::endl;
            return 1;
        }
        return 0;
    }

    if (argc == 2 && std::string_view{argv[1]} == "--coupling-only") {
        try {
            testDelayedLiquidReaction();
            testLiquidReactionMovesBody(BodyMode::Dynamic);
            testLiquidReactionMovesBody(BodyMode::Static);
            testLiquidReactionMovesBody(BodyMode::Kinematic);
        } catch (const std::exception &error) {
            std::cerr << "fluid coupling test failed: " << error.what() << std::endl;
            return 1;
        }
        return 0;
    }

    // --gpu-only: the tests that need the device, past the CPU ones.
    const bool gpuOnly = argc == 2 && (std::string_view{argv[1]} == "--gpu-only" || std::string_view{argv[1]} == "--water");
    // --water: only the liquid-into-water test (needs the device).
    const bool waterOnly = argc == 2 && std::string_view{argv[1]} == "--water";
    try {
        if (gpuOnly) throw std::string_view{"gpu"};
        testPresets();
        testEmits();
        testThreadsKeepTheirVolume();
        testSolidsRoundInFlightEmits();
        testCrowdLeavesTheFloor();
        walls::testJoinAndSpread();
        walls::testSlantedSplat();
        walls::testRunsDownAndDrains();
        walls::testDriesAndBudget();
    } catch (const std::string_view &) {
    } catch (const std::exception &e) {
        std::cerr << "fluid_test failed: " << e.what() << '\n';
        return 1;
    }
    try {
        york::render::Device device;
        device.initialize();
    } catch (const std::exception &error) {
        std::cerr << "no headless Vulkan device, GPU liquid tests skipped: " << error.what() << '\n';
        return kSkip;
    }
    if (waterOnly) {
        try {
            testPourIntoWater();
            testSplashIntoWater();
        } catch (const std::exception &e) {
            std::cerr << "fluid_test failed: " << e.what() << '\n';
            return 1;
        }
        std::cout << "fluid_test water ok\n";
        return 0;
    }
    try {
        testPourOntoFloor();
        testStainsMeshPart();
        testSkinCollision();
        testSkinTrail();
        testSlots();
        testSprayStrikesWall();
        testSettledFilmBecomesPuddle();
        testVolumeConserved();
        testPourIntoWater();
        testSplashIntoWater();
        testPedestalPool();
        testStreamLandsAndStays("Blood", 0.95f);
        testStreamLandsAndStays("Honey", 0.95f);
        // Water may run off the edge; it must not burst or skate.
        testStreamLandsAndStays("Water", 0.0f);
        testRenderedSprayAlone();
        testRenderedStreamStaysVisible(1, 1, "a frame drawn per simulated frame");
        testRenderedStreamStaysVisible(1, 2, "two drawn per simulated frame");
        testRenderedStreamStaysVisible(2, 1, "one drawn per two simulated frames");
    } catch (const std::exception &e) {
        std::cerr << "fluid_test failed: " << e.what() << '\n';
        return 1;
    }
    std::cout << "fluid_test ok\n";
    return 0;
}
