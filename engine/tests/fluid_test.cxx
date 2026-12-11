#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>

#include <glm/glm.hpp>

#include "engine/core/world/world.hxx"
#include "engine/fluid/fluid_instance.hxx"
#include "engine/fluid/fluid_solver.hxx"
#include "engine/fluid/fluid_stains.hxx"
#include "engine/fluid/fluid_system.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/part_instance.hxx"

namespace {
    using namespace york::engine::fluid;

    void check(const bool condition, const char *message) {
        if (!condition) throw std::runtime_error(message);
    }

    FluidSettings smallSettings() {
        FluidSettings s;
        s.smoothingRadius = 0.10f;
        s.particleRadius = 0.025f;
        s.solverIterations = 6;
        return s;
    }

    // Peak particle speed over the whole set, for the settle test.
    float peakSpeed(const FluidSolver &solver) {
        float m = 0.0f;
        for (std::size_t i = 0; i < solver.particleCount(); ++i)
            m = std::max(m, glm::length(solver.velocities()[i]));
        return m;
    }

    // A dropped block of liquid lands on the floor, never sinks through it,
    // stays finite and bounded (no explosion), and dissipates toward rest
    // instead of gaining energy. Tier 1 spreads on a floor rather than holding a
    // deep pool -- deep standing water is the height-field tier -- so this
    // asserts the guarantees Tier 1 actually makes, not a mirror-flat pond.
    void testSettlesOnGround() {
        FluidSolver solver(smallSettings());
        solver.setGroundPlane(true, 0.0f);
        const std::size_t added = solver.emit(EmitBox{{-0.1f, 0.3f, -0.1f}, {0.1f, 0.5f, 0.1f}});
        check(added > 20, "emit should seed a block of particles");

        for (int i = 0; i < 60; ++i) solver.step(1.0f / 120.0f);
        const float early = peakSpeed(solver); // just after impact
        for (int i = 0; i < 740; ++i) solver.step(1.0f / 120.0f);
        const float late = peakSpeed(solver);  // long after

        float lowest = 1e9f;
        for (std::size_t i = 0; i < solver.particleCount(); ++i) {
            const glm::vec3 p = solver.positions()[i];
            const glm::vec3 v = solver.velocities()[i];
            check(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z), "position must be finite");
            check(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z), "velocity must be finite");
            lowest = std::min(lowest, p.y);
        }
        check(lowest > -0.03f, "no particle should sink through the floor");
        check(late < 8.0f, "velocities must stay bounded (no explosion)");
        check(late < early, "the liquid must dissipate, not gain energy");
    }

    // Incompressibility: particles seeded overlapping push apart until the
    // density constraint is satisfied, so the closest pair ends up near the
    // rest spacing rather than stacked on top of each other.
    void testRelaxesOverlap() {
        FluidSolver solver(smallSettings());
        solver.setGroundPlane(false);
        solver.setGravity({0.0f, 0.0f, 0.0f});
        // All within a tenth of a radius: badly overlapping.
        for (int i = 0; i < 27; ++i) {
            const float t = static_cast<float>(i) * 0.001f;
            solver.addParticle({t, t, t});
        }
        const float before = solver.minSpacing();
        for (int i = 0; i < 120; ++i) solver.step(1.0f / 120.0f);
        const float after = solver.minSpacing();
        std::cout << "overlap: min spacing " << before << " -> " << after << "\n";
        check(after > before * 2.0f, "overlapping particles must spread apart");
        check(after > solver.settings().particleRadius, "spacing should reach particle scale");
    }

    // A single particle under gravity rests on the floor at about its radius,
    // not through it and not floating above it.
    void testOneParticleRestsOnFloor() {
        FluidSolver solver(smallSettings());
        solver.setGroundPlane(true, 0.0f);
        solver.addParticle({0.0f, 0.5f, 0.0f});
        for (int i = 0; i < 300; ++i) solver.step(1.0f / 120.0f);
        const float y = solver.positions()[0].y;
        check(std::abs(y - solver.settings().particleRadius) < 0.01f, "particle should rest at ~radius above the floor");
    }

    // Same seed, same steps, identical result: the solver is deterministic, so
    // it can live in the headless test/replay path like the rigid solver.
    void testDeterministic() {
        auto run = [] {
            FluidSolver solver(smallSettings());
            solver.setGroundPlane(true, 0.0f);
            solver.emit(EmitBox{{-0.08f, 0.2f, -0.08f}, {0.08f, 0.4f, 0.08f}, {0.3f, 0.0f, 0.0f}});
            for (int i = 0; i < 150; ++i) solver.step(1.0f / 120.0f);
            glm::vec3 sum{0.0f};
            for (std::size_t i = 0; i < solver.particleCount(); ++i) sum += solver.positions()[i];
            return sum;
        };
        const glm::vec3 a = run();
        const glm::vec3 b = run();
        check(a == b, "two identical runs must match bit for bit");
    }

    // Particles falling past the kill plane are reaped, so splatter does not
    // accumulate forever.
    void testReapBelowKill() {
        FluidSettings s = smallSettings();
        s.killBelowY = -2.0f;
        FluidSolver solver(s);
        solver.setGroundPlane(false);
        solver.addParticle({0.0f, 0.0f, 0.0f});
        const std::size_t before = solver.particleCount();
        for (int i = 0; i < 200; ++i) solver.step(1.0f / 120.0f); // falls freely
        check(before == 1, "one particle seeded");
        check(solver.particleCount() == 0, "particle past the kill plane should be reaped");
    }
}

namespace world_coupled {
    using namespace york::engine;
    using namespace york::engine::physics;

    void check(const bool condition, const char *message) {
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

    FluidInstance *addFluid(World &world) {
        auto fluid = std::make_unique<FluidInstance>();
        FluidInstance *raw = fluid.get();
        world.addChild(std::move(fluid));
        return raw;
    }

    // Liquid poured onto a floor Part (no built-in ground plane: the World's
    // body holds it) comes to rest on top, reports where it landed with the
    // floor's normal, and is drawn one drop per particle.
    void testRestsOnWorldFloor() {
        World world;
        Simulation simulation{world};
        FluidSystem fluids{world, simulation};
        addBox(world, {0.0f, -0.5f, 0.0f}, {4.0f, 1.0f, 4.0f}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world);
        // Particles kept as particles (no stains), drawing their shadows.
        fluid->setStainsEnabled(false);
        fluid->setCastShadows(true);
        const std::size_t poured = fluid->emit({0.0f, 0.4f, 0.0f}, {0.0f, -2.0f, 0.0f}, 300, 0.08f, 0.2f);
        check(poured == 300, "emit did not add every particle");
        for (int tick = 0; tick < 600; ++tick) simulation.step();
        const auto positions = fluid->solver().positions();
        check(positions.size() == 300, "particles were lost on the floor");
        float lowest = 1.0e9f;
        for (const glm::vec3 &p : positions) lowest = std::min(lowest, p.y);
        std::cout << "floor: lowest " << lowest << " m\n";
        check(lowest > -0.005f, "liquid sank into the floor body");
        const auto impacts = fluid->takeImpacts();
        check(!impacts.empty(), "landing on the floor reported no impacts");
        bool upward = true;
        for (const auto &impact : impacts) upward = upward && impact.normal.y > 0.9f && impact.speed > 0.0f;
        check(upward, "floor impacts should face up with a speed");
        check(fluid->takeImpacts().empty(), "impacts were not cleared by the take");

        fluids.setDropMesh(york::render::MeshId{7});
        std::vector<york::render::InstanceBatch> batches;
        std::vector<york::render::FluidDraw> draws;
        fluids.build(batches, draws);
        check(batches.size() == 1 && batches.front().transforms.size() == 300, "one drop per particle in one batch");
        check(batches.front().mesh.value == 7, "drops use the drop mesh");
        check(batches.front().shadowOnly, "the drop batch only casts shadows (the surface is the fluid renderer's)");
        check(draws.size() == 1 && draws.front().particles.size() == 300, "one surface per liquid, every particle in it");
        const glm::vec3 a = draws.front().absorption;
        check(a.x >= 0.0f && a.y >= 0.0f && a.z >= 0.0f, "absorption is non-negative");
    }

    // Poured onto a static floor, the liquid leaves the simulation as stains:
    // no particles left, every drop's volume in the stains, the landings
    // still reported, and drawn as stains with no drop shadows by default.
    void testStainsOnWorldFloor() {
        World world;
        Simulation simulation{world};
        FluidSystem fluids{world, simulation};
        addBox(world, {0.0f, -0.5f, 0.0f}, {4.0f, 1.0f, 4.0f}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world);
        check(fluid->applyPreset("Blood"), "Blood is a preset");
        check(!fluid->applyPreset("Lava"), "an unknown preset is refused");
        const std::size_t poured = fluid->emit({0.0f, 0.4f, 0.0f}, {0.0f, -2.0f, 0.0f}, 200, 0.08f, 0.2f);
        for (int tick = 0; tick < 600; ++tick) simulation.step();
        check(fluid->particleCount() == 0, "liquid on a static floor should all have become stains");
        const auto stains = fluid->stains().stains();
        float volume = 0.0f;
        for (const fluid::Stain &stain : stains) volume += stain.volume;
        const float expected = static_cast<float>(poured) * fluid->particleVolume();
        std::cout << "stains: " << stains.size() << " from " << poured << " drops, volume " << volume << " of "
                  << expected << " m^3\n";
        glm::vec3 lo{1e9f}, hi{-1e9f};
        float biggest = 0.0f;
        for (const fluid::Stain &stain : stains) {
            lo = glm::min(lo, stain.position);
            hi = glm::max(hi, stain.position);
            biggest = std::max(biggest, stain.volume);
        }
        std::cout << "stains span " << hi.x - lo.x << " x " << hi.z - lo.z << " m, biggest holds "
                  << biggest / expected * 100.0f << "%\n";
        check(!stains.empty() && stains.size() < poured / 2, "a pour should pool into stains, not one per drop");
        check(std::abs(volume - expected) < expected * 1.0e-3f, "stains must hold all the liquid poured");
        for (const fluid::Stain &stain : stains) {
            check(stain.normal.y > 0.99f && !stain.wall, "floor stains lie flat");
            check(std::abs(stain.position.y) < 0.02f, "stains lie on the floor's top");
            check(stain.radius > 0.0f, "a stain has spread");
        }
        check(!fluid->takeImpacts().empty(), "landings are still reported");

        fluids.setDropMesh(york::render::MeshId{7});
        std::vector<york::render::InstanceBatch> batches;
        std::vector<york::render::FluidDraw> draws;
        fluids.build(batches, draws);
        check(batches.empty(), "no drop shadows unless CastShadows");
        check(draws.size() == 1 && draws.front().particles.empty() && draws.front().stains.size() == stains.size(),
              "stains are drawn with the liquid");
        const std::size_t floorStains = stains.size();
        {
            // A static crate with blood on it, then destroyed: its stains go.
            Part *crate = addBox(world, {2.0f, 0.25f, 0.0f}, {0.5f, 0.5f, 0.5f}, BodyMode::Static);
            fluid->emit({2.0f, 0.7f, 0.0f}, {0.0f, -1.0f, 0.0f}, 10, 0.02f, 0.0f);
            for (int tick = 0; tick < 120; ++tick) simulation.step();
            const std::size_t withCrate = fluid->stains().size();
            check(withCrate > floorStains, "blood on the crate stains it");
            crate->destroy();
            for (int tick = 0; tick < 4; ++tick) simulation.step();
            std::cout << "crate: " << withCrate << " stains with it, " << fluid->stains().size() << " after\n";
            check(fluid->stains().size() == floorStains, "a destroyed part's stains go with it");
        }
    }

    // Blood thrown at a static wall runs down it; drops landing on a body
    // that moves stay particles (nothing to lie still on).
    void testRunsDownWall() {
        World world;
        Simulation simulation{world, {.gravity = {0.0f, -9.81f, 0.0f}}};
        FluidSystem fluids{world, simulation};
        addBox(world, {0.0f, 1.0f, -0.6f}, {3.0f, 2.0f, 0.2f}, BodyMode::Static);
        FluidInstance *fluid = addFluid(world);
        fluid->applyPreset("Blood");
        fluid->emit({0.0f, 1.2f, 0.0f}, {0.0f, 0.5f, -4.0f}, 60, 0.02f, 0.3f);
        for (int tick = 0; tick < 1200; ++tick) simulation.step();
        float run = 0.0f;
        bool onWall = false;
        for (const fluid::Stain &stain : fluid->stains().stains()) {
            onWall = onWall || stain.wall;
            if (stain.wall) run = std::max(run, stain.runLength);
        }
        std::cout << "wall: " << fluid->stains().size() << " stains, longest run " << run << " m\n";
        check(onWall, "blood thrown at a wall stains it");
        check(run > 0.05f, "a wall stain holding more than the wall holds runs down it");
    }

    // Drops sitting on a platform moving sideways go with it: the surface's
    // own velocity is what they rest against.
    void testCarriedByMovingBody() {
        World world;
        Simulation simulation{world, {.gravity = {0.0f, -9.81f, 0.0f}}};
        FluidSystem fluids{world, simulation};
        Part *platform = addBox(world, {0.0f, -0.5f, 0.0f}, {3.0f, 1.0f, 3.0f}, BodyMode::Kinematic);
        FluidInstance *fluid = addFluid(world);
        fluid->setFriction(0.9f);
        fluid->emit({0.0f, 0.1f, 0.0f}, {0.0f, 0.0f, 0.0f}, 40, 0.05f, 0.0f);
        const BodyHandle handle = simulation.bodyFor(*platform).value();
        const float speed = 1.0f;
        float x = 0.0f;
        for (int tick = 0; tick < 450; ++tick) {
            x += speed / 300.0f;
            simulation.setKinematicTarget(handle, PFrame{.position = {x, -0.5f, 0.0f}});
            simulation.step();
        }
        float mean = 0.0f;
        for (const glm::vec3 &v : fluid->solver().velocities()) mean += v.x;
        mean /= static_cast<float>(fluid->particleCount());
        std::cout << "carried: platform " << speed << " m/s, drops " << mean << " m/s\n";
        check(mean > 0.6f * speed, "drops on a moving body were not carried with it");
    }
}

// The surface layer alone: landings join or start stains, slanted ones
// stretch, puddles evaporate, the field keeps to its budget.
namespace surface {
    using namespace york::engine::fluid;

    void testDepositsJoinAndSpread() {
        StainField field;
        StainSettings settings;
        settings.filmThickness = 0.001f;
        settings.spreadTime = 0.5f;
        settings.dryTime = 0.0f;
        field.setSettings(settings);
        const float drop = 2.0e-6f;
        for (int i = 0; i < 20; ++i)
            field.deposit({0.001f * static_cast<float>(i), 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, drop, 0);
        check(field.size() == 1, "slow drops landing on one spot pool into one stain");
        const float small = field.stains()[0].radius;
        for (int i = 0; i < 300; ++i) field.step(1.0f / 60.0f);
        const float spread = field.stains()[0].radius;
        const float full = std::sqrt(field.areaFor(20.0f * drop) / 3.14159265f);
        std::cout << "spread: " << small << " -> " << spread << " m (full " << full << ")\n";
        check(spread > small * 2.0f, "a stain spreads after it lands");
        check(std::abs(spread - full) < full * 0.05f, "it spreads to the area its volume covers");
        field.deposit({1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, drop, 0);
        check(field.size() == 2, "a drop landing well away starts its own stain");
        field.deposit({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, drop, 5);
        check(field.size() == 3, "on another body it is another stain");
    }

    void testSlantedSplat() {
        StainField field;
        // At 30 degrees to the floor, 6 m/s: an ellipse twice as long as wide.
        const glm::vec3 velocity = glm::vec3{std::cos(0.5236f), -std::sin(0.5236f), 0.0f} * 6.0f;
        field.deposit({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, velocity, 2.0e-6f, 0);
        const Stain &stain = field.stains()[0];
        std::cout << "splat: elongation " << stain.elongation << ", splash " << stain.splash << "\n";
        check(std::abs(stain.elongation - 2.0f) < 0.05f, "length over width is 1 / sin(angle of impact)");
        check(stain.along.x > 0.99f, "it stretches the way the drop was going");
        check(stain.splash > 0.3f, "a fast landing splashes");
    }

    void testEvaporatesAndBudget() {
        StainField field;
        StainSettings settings;
        settings.dryTime = 2.0f;
        settings.residue = 0.0f;
        settings.maxStains = 8;
        field.setSettings(settings);
        for (int i = 0; i < 20; ++i)
            field.deposit({static_cast<float>(i), 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {}, 1.0e-6f, 0);
        check(field.size() == 8, "the field keeps to MaxStains");
        // A pool still being fed outlasts small spots made after it.
        field.clear();
        field.deposit({50.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {}, 1.0e-6f, 0);
        for (int i = 0; i < 30; ++i) field.deposit({50.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {}, 1.0e-6f, 0);
        for (int i = 0; i < 20; ++i)
            field.deposit({static_cast<float>(i), 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {}, 1.0e-6f, 0);
        bool pool = false;
        for (const Stain &stain : field.stains()) pool = pool || stain.position.x == 50.0f;
        check(field.size() == 8 && pool, "when full the least stain goes, not a big pool");
        field.removeBody(0);
        check(field.size() == 8, "terrain stains are not a body's");
        field.clear();
        for (int i = 0; i < 150; ++i) field.step(1.0f / 60.0f);
        check(field.size() == 0, "water with no residue dries away");

        settings.residue = 1.0f;
        field.setSettings(settings);
        field.deposit({}, {0.0f, 1.0f, 0.0f}, {}, 1.0e-6f, 0);
        for (int i = 0; i < 150; ++i) field.step(1.0f / 60.0f);
        check(field.size() == 1 && field.dryness(field.stains()[0]) == 1.0f, "blood dries and stays");
    }

    // Rain: no interactions between drops, so the solver skips the
    // neighbour search; the drops still fall and land as wet spots.
    void testBallisticRain() {
        FluidSettings s;
        s.particleRadius = 0.0015f;
        s.smoothingRadius = 0.004f;
        s.solverIterations = 0;
        s.depositOnContact = true;
        FluidMaterial m;
        m.viscosity = 0.0f;
        m.cohesion = 0.0f;
        FluidSolver solver{s, m};
        for (int i = 0; i < 400; ++i)
            solver.addParticle({static_cast<float>(i % 20) * 0.1f, 1.0f + static_cast<float>(i / 20) * 0.05f, 0.0f},
                               {0.0f, -6.0f, 0.0f});
        std::size_t deposited = 0;
        for (int i = 0; i < 120; ++i) {
            solver.step(1.0f / 120.0f);
            deposited += solver.deposits().size();
            for (const Deposit &d : solver.deposits())
                check(d.normal.y > 0.99f && d.velocity.y < 0.0f, "rain lands on the ground plane moving down");
        }
        check(deposited == 400 && solver.particleCount() == 0, "every raindrop landed and left");
    }
}

// Cost and determinism across thread counts: the same pour, stepped on one
// thread and on four, ends bit-identical; prints the per-step cost of each.
#include <chrono>
#include "engine/physics/detail/workers.hxx"
namespace threaded {
    using namespace york::engine::fluid;
    void testSameOnAnyThreads() {
        const auto run = [](unsigned threads, double &ms) {
            FluidSettings s;
            s.particleRadius = 0.02f;
            s.smoothingRadius = 0.052f;
            s.maxParticles = 20000;
            FluidSolver solver{s, {}};
            const float side = 13 * 0.026f;
            solver.emit({{0.0f, 0.05f, 0.0f}, {side, side + 0.05f, side}, {0.0f, 0.0f, 0.0f}});
            york::engine::physics::detail::Workers workers{threads};
            if (threads > 1)
                solver.setParallel([&workers](std::size_t count, const std::function<void(std::size_t, std::size_t)> &work) {
                    workers.parallelFor(count, work);
                });
            const auto started = std::chrono::steady_clock::now();
            for (int i = 0; i < 60; ++i) solver.step(1.0f / 120.0f);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() / 60.0;
            return std::vector<glm::vec3>(solver.positions().begin(), solver.positions().end());
        };
        double one = 0.0, four = 0.0;
        const auto a = run(1, one);
        const auto b = run(4, four);
        std::cout << a.size() << " particles: " << one << " ms/step on 1 thread, " << four << " on 4\n";
        check(a.size() == b.size(), "thread count changed the particle count");
        bool same = true;
        for (std::size_t i = 0; i < a.size(); ++i) same = same && a[i] == b[i];
        check(same, "thread count changed the result");
    }
}

int main() {
    try {
        testSettlesOnGround();
        testRelaxesOverlap();
        testOneParticleRestsOnFloor();
        testDeterministic();
        testReapBelowKill();
        world_coupled::testRestsOnWorldFloor();
        world_coupled::testStainsOnWorldFloor();
        world_coupled::testRunsDownWall();
        world_coupled::testCarriedByMovingBody();
        surface::testDepositsJoinAndSpread();
        surface::testSlantedSplat();
        surface::testEvaporatesAndBudget();
        surface::testBallisticRain();
        threaded::testSameOnAnyThreads();
    } catch (const std::exception &e) {
        std::cerr << "fluid_test failed: " << e.what() << '\n';
        return 1;
    }
    std::cout << "fluid_test ok\n";
    return 0;
}
