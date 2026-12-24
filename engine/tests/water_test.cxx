// WaterTest: the CPU half of YorkFluid's water (P10): the JONSWAP wave
// mirror (WaveField), the WaterBody that holds it, and the buoyancy and drag
// the WaterSystem gives bodies. No GPU: all of it is arithmetic and the
// physics tick, so it runs everywhere.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/world/world.hxx"
#include "engine/fluid/water_body.hxx"
#include "engine/fluid/water_field.hxx"
#include "engine/fluid/water_system.hxx"
#include "engine/fluid/water_waves.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/part_instance.hxx"

namespace {
    using namespace york::engine;
    using namespace york::engine::physics;

    void check(const bool condition, const std::string &message) {
        if (!condition) throw std::runtime_error(message);
    }

    // ---- The wave mirror -----------------------------------------------------
    void testWaves() {
        // No wind: flat.
        {
            const fluid::WaveField flat{fluid::WaveSettings{.windSpeed = 0.0f}};
            check(flat.height(3.0f, 4.0f, 5.0f) == 0.0f, "no wind is flat water");
            check(flat.significantHeight() == 0.0f, "no wind has no wave height");
        }
        // The sea state follows the wind. The 16 components must carry the
        // JONSWAP spectrum's energy (checked against a fine numeric integral
        // of the same S(w), within 5%), and land in the range of Hasselmann's
        // fetch-limited fit, Hs = 0.0016 (U^2 / g) sqrt(g F / U^2) (a separate
        // empirical fit that runs 20-35% lower than the standard JONSWAP
        // alpha at these fetches, so only a loose bound).
        for (const float wind : {6.0f, 10.0f, 15.0f}) {
            const double fetch = 50000.0;
            const fluid::WaveField field{fluid::WaveSettings{.windSpeed = wind, .fetch = static_cast<float>(fetch)}};
            const double g = fluid::WaveField::kGravity;
            const double peak = 22.0 * std::cbrt(g * g / (wind * fetch));
            const double alpha = 0.076 * std::pow(static_cast<double>(wind) * wind / (fetch * g), 0.22);
            double m0 = 0.0;
            const double step = peak * 1.0e-4;
            for (double w = 0.2 * peak; w < 12.0 * peak; w += step) {
                const double sigma = w <= peak ? 0.07 : 0.09;
                const double r = std::exp(-(w - peak) * (w - peak) / (2.0 * sigma * sigma * peak * peak));
                m0 += alpha * g * g / std::pow(w, 5.0) * std::exp(-1.25 * std::pow(peak / w, 4.0)) * std::pow(3.3, r) * step;
            }
            const double integral = 4.0 * std::sqrt(m0);
            const double fit = 0.0016 * wind * wind / g * std::sqrt(g * fetch / (wind * wind));
            const double hs = field.significantHeight();
            std::cout << "  wind " << wind << " m/s, fetch 50 km: Hs " << hs << " m (JONSWAP integral " << integral
                      << ", Hasselmann fit " << fit << ")\n";
            check(std::abs(hs - integral) < 0.05 * integral, "the components carry the JONSWAP spectrum's energy");
            check(hs > 0.7 * fit && hs < 1.5 * fit, "the sea state is in the range of the fetch-limited fit");
        }
        // More fetch, bigger waves; more wind, bigger waves.
        const auto hs = [](const float wind, const float fetch) {
            return fluid::WaveField{fluid::WaveSettings{.windSpeed = wind, .fetch = fetch}}.significantHeight();
        };
        check(hs(10.0f, 100000.0f) > hs(10.0f, 10000.0f), "longer fetch, bigger sea");
        check(hs(14.0f, 30000.0f) > hs(8.0f, 30000.0f), "stronger wind, bigger sea");

        const fluid::WaveField sea{fluid::WaveSettings{.windSpeed = 10.0f, .fetch = 50000.0f, .seed = 7}};
        // Deterministic: same settings, same sea; another seed, another.
        const fluid::WaveField again{fluid::WaveSettings{.windSpeed = 10.0f, .fetch = 50000.0f, .seed = 7}};
        const fluid::WaveField other{fluid::WaveSettings{.windSpeed = 10.0f, .fetch = 50000.0f, .seed = 8}};
        check(sea.height(12.0f, -3.0f, 4.0f) == again.height(12.0f, -3.0f, 4.0f), "a seed gives the same sea");
        check(sea.height(12.0f, -3.0f, 4.0f) != other.height(12.0f, -3.0f, 4.0f), "another seed, another sea");

        // Dispersion: w^2 = g k tanh(k d) for every component, and the long
        // waves are faster than the short.
        float previous = 1.0e9f;
        for (int i = 0; i < fluid::WaveField::kWaveCount; ++i) {
            const float w = sea.angularFrequencyOf(i);
            const float k = 2.0f * std::numbers::pi_v<float> / sea.wavelengthOf(i);
            check(std::abs(w * w - fluid::WaveField::kGravity * k * std::tanh(k * 1000.0f)) < 1.0e-3f * w * w,
                  "components obey the dispersion relation");
            const float speed = w / k;
            check(speed < previous * 1.0001f || i == 0, "phase speed falls with frequency");
            previous = speed;
        }
        // Shallow water: every wave slows toward sqrt(g d).
        const float depth = 2.0f;
        const float shallow = fluid::waveNumber(1.0f, depth);
        const float speed = 1.0f / shallow;
        check(speed < std::sqrt(fluid::WaveField::kGravity * depth) * 1.01f, "shallow waves are slower than sqrt(g d)");
        const float deepK = fluid::waveNumber(1.0f, 1000.0f);
        check(std::abs(deepK - 1.0f / fluid::WaveField::kGravity) < 1.0e-3f, "deep waves: k = w^2 / g");

        // The normal is the surface's slope; the velocity is its time derivative
        // (at the surface the vertical orbital speed is d eta / dt).
        const float x = 20.0f, z = -7.0f, t = 3.3f, e = 0.01f;
        const auto s = sea.sample(x, z, t);
        const float dx = (sea.height(x + e, z, t) - sea.height(x - e, z, t)) / (2.0f * e);
        const float dz = (sea.height(x, z + e, t) - sea.height(x, z - e, t)) / (2.0f * e);
        const glm::vec3 numeric = glm::normalize(glm::vec3{-dx, 1.0f, -dz});
        check(glm::length(numeric - s.normal) < 1.0e-3f, "the normal is the slope");
        const float dt = 1.0e-3f;
        const float rate = (sea.height(x, z, t + dt) - sea.height(x, z, t - dt)) / (2.0f * dt);
        const glm::vec3 v = sea.velocity(x, 0.0f, z, t);
        check(std::abs(v.y - rate) < 0.02f + 0.02f * std::abs(rate), "vertical water speed at the surface is d eta / dt");
        // Orbital motion dies away with depth.
        const glm::vec3 deep = sea.velocity(x, -sea.wavelengthOf(0), z, t);
        check(glm::length(deep) < 0.2f * glm::length(v) + 1.0e-4f, "waves' motion decays with depth");
        check(sea.maxHeight() >= std::abs(s.height), "maxHeight bounds the surface");
        std::cout << "  waves ok: Hs(10 m/s) " << sea.significantHeight() << " m, peak period " << sea.peakPeriod() << " s\n";
    }


    // ---- The height field --------------------------------------------------------
    void testField() {
        using fluid::WaterField;
        using fluid::WaterFieldSettings;
        // Still water stays still, and not a unit of it is lost.
        {
            WaterFieldSettings settings{.nx = 40, .nz = 40, .cell = 1.0f};
            std::vector<float> bed(1600, -3.0f);
            WaterField field{settings, bed, 0.0f};
            for (int i = 0; i < 600; ++i) field.advance(1.0f / 60.0f);
            check(std::abs(field.levelAt(20.0f, 20.0f)) < 1.0e-4f, "a flat pond stays level");
            check(field.volume() == field.initialVolume(), "a closed pond keeps every unit");
            check(std::abs(field.velocityAt(10.0f, 10.0f).x) < 1.0e-4f, "and does not move");
        }
        // A disturbance travels at sqrt(g d): a bump 30 m from a probe in 2 m of
        // water peaks there at 30 / 4.43 = 6.8 s.
        {
            WaterFieldSettings settings{.nx = 200, .nz = 4, .cell = 0.5f, .manning = 0.0f};
            std::vector<float> bed(800, -2.0f);
            WaterField field{settings, bed, 0.0f};
            field.exchange(20.0f, 1.0f, 0.5 * 0.5 * 4 * 0.5); // 0.5 m^3 over four 0.25 m^2 cells' width: a few cm bump
            double best = -1.0, when = 0.0;
            const float dt = 1.0f / 60.0f;
            for (int i = 0; i < 60 * 12; ++i) {
                field.advance(dt);
                const double h = field.levelAt(50.0f, 1.0f);
                if (h > best) { best = h; when = (i + 1) * dt; }
            }
            const double expected = 30.0 / std::sqrt(9.81 * 2.0);
            std::cout << "  bump peak reached the probe at " << when << " s (sqrt(g d): " << expected << " s)\n";
            check(std::abs(when - expected) < 0.1 * expected, "disturbances travel at sqrt(g d)");
            check(field.volume() == field.initialVolume() + field.ledger(), "volume balances through the exchange");
        }
        // A river: fed at one end over a sloping bed, open at the other, it
        // settles to Manning's normal depth carrying all it is given.
        {
            const int nx = 200, nz = 6;
            const float slope = 0.001f, n = 0.03f, q = 2.0f; // m^2/s per metre of width
            WaterFieldSettings settings{.nx = nx, .nz = nz, .cell = 1.0f, .manning = n, .open = {false, true, false, false}};
            std::vector<float> bed(static_cast<std::size_t>(nx * nz));
            for (int j = 0; j < nz; ++j)
                for (int i = 0; i < nx; ++i) bed[static_cast<std::size_t>(j * nx + i)] = -slope * (static_cast<float>(i) + 0.5f);
            WaterField field{settings, bed, 1.5f};
            field.setSideSource(0, q * nz);
            for (int i = 0; i < 60 * 500; ++i) field.advance(1.0f / 60.0f);
            const double normal = std::pow(q * n / std::sqrt(slope), 0.6);
            const double depth = field.depthAt(120.0f, 3.0f);
            const double flow = field.flowAcrossX(120);
            std::cout << "  river: depth " << depth << " m (Manning " << normal << "), flow " << flow << " m^3/s (fed " << q * nz
                      << "), ledger " << field.ledger() << "\n";
            check(std::abs(depth - normal) < 0.12 * normal, "a river settles to its normal depth");
            check(std::abs(flow - q * nz) < 0.05 * q * nz, "and carries what it is fed");
            check(std::abs(field.volume() - field.initialVolume() - field.ledger()) < 1.0e-6, "with every unit accounted for");
            const glm::vec2 v = field.velocityAt(120.0f, 3.0f);
            check(std::abs(v.x - q / normal) < 0.15 * q / normal, "the current is flow over depth");
        }
        std::cout << "  field ok\n";
    }

    // ---- The body ------------------------------------------------------------
    WaterBodyInstance *addWater(World &world, const float windSpeed, const glm::vec3 current = glm::vec3{0.0f}) {
        auto water = std::make_unique<WaterBodyInstance>();
        water->setPosition({0.0f, -5.0f, 0.0f}); // rest level at y = 0
        water->setSize({60.0f, 10.0f, 60.0f});
        water->setWindSpeed(windSpeed);
        water->setCurrent(current);
        WaterBodyInstance *raw = water.get();
        world.addChild(std::move(water));
        return raw;
    }

    Part *addFloater(World &world, const Part::Shape shape, const glm::vec3 size, const glm::vec3 position,
                     const float density) {
        auto part = std::make_unique<Part>(shape, size);
        Collider collider;
        switch (shape) {
            case Part::Shape::Ball: collider.geometry = Shapes::Sphere{size.x * 0.5f}; break;
            default: collider.geometry = Shapes::Box{size.x, size.z, size.y}; break;
        }
        collider.density = density;
        part->setColliders({collider});
        part->setBodyMode(BodyMode::Dynamic);
        part->setPosition(position);
        Part *raw = part.get();
        world.addChild(std::move(part));
        return raw;
    }

    void testBody() {
        World world;
        WaterBodyInstance *water = addWater(world, 0.0f);
        check(std::abs(water->restLevel()) < 1.0e-5f && std::abs(water->bedLevel() + 10.0f) < 1.0e-5f, "level and bed");
        check(water->covers(29.0f, -29.0f) && !water->covers(31.0f, 0.0f), "covers its footprint");
        check(water->submerged({0.0f, -1.0f, 0.0f}), "a point under the surface is submerged");
        check(!water->submerged({0.0f, 0.5f, 0.0f}) && !water->submerged({0.0f, -11.0f, 0.0f}), "above and below are not");
        check(!water->submerged({40.0f, -1.0f, 0.0f}), "beside the water is dry");
        water->setCurrent({1.0f, 0.0f, 2.0f});
        const glm::vec3 flow = water->velocityAt({0.0f, -2.0f, 0.0f});
        check(std::abs(flow.x - 1.0f) < 1.0e-5f && std::abs(flow.z - 2.0f) < 1.0e-5f, "flat water moves with its current");
        check(water->density() == 1000.0f, "plain water is 1000 kg/m^3");
        // Waves ride on the level and move with the body's clock.
        water->setWindSpeed(10.0f);
        const float before = water->surfaceHeight(3.0f, 4.0f);
        water->advance(2.5f);
        check(before != water->surfaceHeight(3.0f, 4.0f), "waves move as the clock runs");
        bool threw = false;
        try { water->setWindSpeed(std::nanf("")); } catch (const std::invalid_argument &) { threw = true; }
        check(threw, "a non-finite wind speed is rejected");
        // Drawing: the grid is laid on the true surface, over the whole
        // footprint, finest at the viewer.
        {
            check(water->visualTransform().mesh.value == 0, "no mesh, nothing to draw");
            water->setSurfaceMesh(york::render::MeshId{7}, std::nullopt);
            water->updateSurface({-20.0f, 5.0f, 10.0f});
            const auto vertices = water->surfaceVertices();
            const std::size_t row = WaterBodyInstance::kSurfaceQuads + 1;
            check(vertices.size() == row * row, "the grid has its vertices");
            float worst = 0.0f;
            for (const auto &v : vertices) {
                check(water->covers(v.position.x, v.position.z) || std::abs(std::abs(v.position.x) - 30.0f) < 1.0e-3f ||
                          std::abs(std::abs(v.position.z) - 30.0f) < 1.0e-3f, "every vertex lies over the water");
                worst = std::max(worst, std::abs(v.position.y - water->surfaceHeight(v.position.x, v.position.z)));
                check(std::abs(glm::length(v.normal) - 1.0f) < 1.0e-3f && v.normal.y > 0.0f, "normals point up");
            }
            check(worst < 1.0e-4f, "vertices are on the surface");
            check(vertices.front().position.x < -29.99f && vertices.back().position.x > 29.99f, "the grid spans the footprint");
            // Cells are small near the viewer and grow away from it.
            const std::size_t centre = row / 2;
            const float near = vertices[centre * row + centre + 1].position.x - vertices[centre * row + centre].position.x;
            const float far = vertices[centre * row + row - 1].position.x - vertices[centre * row + row - 2].position.x;
            check(near < far * 0.2f, "the grid is finer near the viewer than at its edge");
            const york::render::RenderItem item = water->visualTransform();
            check(item.mesh.value == 7 && item.waterSurface && item.deformedVertices.size() == vertices.size(), "the item draws the grid");
            // What it costs a frame (rebuilding the 26k-vertex surface from the 16 waves).
            const auto started = std::chrono::steady_clock::now();
            for (int n = 0; n < 50; ++n) water->updateSurface({static_cast<float>(n), 5.0f, 10.0f});
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() / 50.0;
            std::cout << "  surface rebuild: " << ms << " ms per frame\n";
        }
        std::cout << "  body ok\n";
    }

    // ---- Buoyancy -------------------------------------------------------------
    void testFloating() {
        // A cube of half the water's density floats half under, at rest.
        {
            World world;
            Simulation simulation{world};
            WaterSystem waters{world, simulation};
            addWater(world, 0.0f);
            Part *cube = addFloater(world, Part::Shape::Box, {1.0f, 1.0f, 1.0f}, {0.0f, 1.0f, 0.0f}, 500.0f);
            float low = 1.0e9f, high = -1.0e9f;
            for (int tick = 0; tick < 240 * 12; ++tick) {
                simulation.step();
                if (tick >= 240 * 9) {
                    low = std::min(low, cube->worldPosition().y);
                    high = std::max(high, cube->worldPosition().y);
                }
            }
            const float draft = 0.5f - cube->worldPosition().y; // bottom at y - 0.5
            std::cout << "  cube (500 kg/m^3): centre y " << cube->worldPosition().y << " (draft " << draft
                      << " m), last 3 s range " << (high - low) << " m\n";
            check(std::abs(cube->worldPosition().y) < 0.01f, "a half-density cube floats with its centre at the surface");
            check(high - low < 0.005f, "and comes to rest");
            check(!waters.floating().empty(), "the system reports the floating body");
        }
        // A ball of half density floats with its centre at the surface (half under).
        {
            World world;
            Simulation simulation{world};
            WaterSystem waters{world, simulation};
            addWater(world, 0.0f);
            Part *ball = addFloater(world, Part::Shape::Ball, {1.0f, 1.0f, 1.0f}, {0.0f, 2.0f, 0.0f}, 500.0f);
            for (int tick = 0; tick < 240 * 12; ++tick) simulation.step();
            std::cout << "  ball (500 kg/m^3): centre y " << ball->worldPosition().y << "\n";
            check(std::abs(ball->worldPosition().y) < 0.01f, "a half-density ball floats half under");
        }
        // Lighter floats higher: a quarter-density cube sits a quarter under.
        {
            World world;
            Simulation simulation{world};
            WaterSystem waters{world, simulation};
            addWater(world, 0.0f);
            Part *cube = addFloater(world, Part::Shape::Box, {1.0f, 1.0f, 1.0f}, {0.0f, 1.0f, 0.0f}, 250.0f);
            for (int tick = 0; tick < 240 * 12; ++tick) simulation.step();
            const float draft = 0.5f - cube->worldPosition().y;
            std::cout << "  cube (250 kg/m^3): draft " << draft << " m (expect 0.25)\n";
            check(std::abs(draft - 0.25f) < 0.01f, "draft follows the density ratio");
        }
        // Denser than water sinks; the force is rho g V while it is under.
        {
            World world;
            Simulation simulation{world};
            WaterSystem waters{world, simulation};
            addWater(world, 0.0f);
            Part *rock = addFloater(world, Part::Shape::Box, {1.0f, 1.0f, 1.0f}, {0.0f, -3.0f, 0.0f}, 2000.0f);
            simulation.step();
            check(waters.floating().size() == 1, "a sunk body is still in the water");
            const auto &f = waters.floating().front();
            check(std::abs(f.buoyancy.y - 1000.0f * 9.81f) < 1.0f, "fully under: buoyancy is rho g V");
            check(std::abs(f.submergedFraction - 1.0f) < 1.0e-4f, "fully under: the whole body");
            const float before = rock->worldPosition().y;
            for (int tick = 0; tick < 240 * 2; ++tick) simulation.step();
            check(rock->worldPosition().y < before - 0.5f, "a dense body sinks");
            std::cout << "  rock sank from " << before << " to " << rock->worldPosition().y << "\n";
        }
        // Dry: a body above the water feels nothing.
        {
            World world;
            Simulation simulation{world};
            WaterSystem waters{world, simulation};
            addWater(world, 10.0f);
            addFloater(world, Part::Shape::Box, {1.0f, 1.0f, 1.0f}, {0.0f, 30.0f, 0.0f}, 500.0f);
            simulation.step();
            check(waters.floating().empty(), "a body high above the water is dry");
        }
        std::cout << "  floating ok\n";
    }


    // A river body: fed at one end, a floating cube is carried downstream at
    // the river's speed, and rests at its surface.
    void testRiver() {
        World world;
        Simulation simulation{world};
        WaterSystem waters{world, simulation};
        auto made = std::make_unique<WaterBodyInstance>();
        WaterBodyInstance *river = made.get();
        river->setPosition({0.0f, -0.75f, 0.0f});
        river->setSize({120.0f, 1.5f, 8.0f});
        river->setWindSpeed(0.0f);
        river->setFlow(true);
        river->setCellSize(1.0f);
        river->setBedSlope(0.001f);
        river->setCurrent({1.0f, 0.0f, 0.0f}); // flows toward +x
        river->setFlowRate(16.0f);             // 2 m^2/s over its 8 m width
        world.addChild(std::move(made));
        // Let the river come to its flow (the field runs on the physics clock),
        // then put a cube in near its head.
        for (int tick = 0; tick < 240 * 420; ++tick) simulation.step();
        Part *cube = addFloater(world, Part::Shape::Box, {0.6f, 0.6f, 0.6f},
                                {-30.0f, river->surfaceHeight(-30.0f, 0.0f), 0.0f}, 500.0f);
        for (int tick = 0; tick < 240 * 20; ++tick) simulation.step();
        const float x0 = cube->worldPosition().x;
        const glm::vec2 current = river->field()->velocityAt(x0, 0.0f);
        const float depth = river->field()->depthAt(x0, 0.0f);
        const auto body = simulation.bodyFor(*cube);
        check(body.has_value(), "the cube has a body");
        const float speed = simulation.body(*body)->linearVelocity.x;
        std::cout << "  river at x " << x0 << ": depth " << depth << " m, current " << current.x << " m/s, cube " << speed
                  << " m/s, cube y " << cube->worldPosition().y << ", surface " << river->surfaceHeight(x0, 0.0f)
                  << "\n";
        check(current.x > 0.3f, "the river runs");
        check(std::abs(speed - current.x) < 0.25f * current.x + 0.1f, "the cube moves with the current");
        check(x0 > -25.0f && x0 < 0.0f, "and is carried downstream");
        check(std::abs(cube->worldPosition().y - river->surfaceHeight(x0, 0.0f)) < 0.15f, "and rides at the surface");
        check(river->field()->volume() == river->field()->initialVolume() + river->field()->ledger(), "the river's volume balances");
    }

    void testCurrentAndWaves() {
        // A current carries a floating cube along, to about its speed.
        {
            World world;
            Simulation simulation{world};
            WaterSystem waters{world, simulation};
            addWater(world, 0.0f, {2.0f, 0.0f, 0.0f});
            Part *cube = addFloater(world, Part::Shape::Box, {1.0f, 1.0f, 1.0f}, {-25.0f, 0.0f, 0.0f}, 500.0f);
            for (int tick = 0; tick < 240 * 8; ++tick) simulation.step();
            const auto body = simulation.bodyFor(*cube);
            check(body.has_value(), "the cube has a body");
            const float speed = simulation.body(*body)->linearVelocity.x;
            std::cout << "  cube in a 2 m/s current: " << speed << " m/s after 8 s, x " << cube->worldPosition().x << "\n";
            check(speed > 1.4f && speed < 2.4f, "a current carries a floating body at about its speed");
        }
        // On waves a floater follows the surface: its height tracks the water's.
        {
            World world;
            Simulation simulation{world};
            WaterSystem waters{world, simulation};
            WaterBodyInstance *water = addWater(world, 9.0f);
            Part *cube = addFloater(world, Part::Shape::Box, {1.0f, 1.0f, 1.0f}, {0.0f, 1.0f, 0.0f}, 500.0f);
            double error = 0.0, amplitude = 0.0;
            int count = 0;
            for (int tick = 0; tick < 240 * 30; ++tick) {
                simulation.step();
                if (tick > 240 * 8) {
                    const float level = water->surfaceHeight(cube->worldPosition().x, cube->worldPosition().z);
                    error += std::abs(cube->worldPosition().y - level);
                    amplitude += std::abs(level);
                    ++count;
                }
            }
            std::cout << "  cube on waves (Hs " << water->waves().significantHeight() << " m): mean |y - surface| "
                      << error / count << " m, mean |surface| " << amplitude / count << " m, x " << cube->worldPosition().x << "\n";
            check(water->waves().significantHeight() > 0.2f, "the sea has waves");
            check(error / count < 0.5f * std::max(amplitude / count, 0.05), "a floater follows the waves");
            check(cube->worldPosition().y > -2.0f && cube->worldPosition().y < 3.0f, "and stays afloat");
        }
        std::cout << "  current and waves ok\n";
    }
}

namespace {
    // A sea over real ground: it stands in the low places, its waves grow as
    // the water shallows and flatten to nothing at the shore.
    void testBeach() {
        World world;
        Simulation simulation{world};
        WaterSystem waters{world, simulation};
        auto &terrain = static_cast<TerrainInstance &>(world.addChild(std::make_unique<TerrainInstance>()));
        terrain.setSize(400.0f);
        terrain.setHeight(24.0f);
        terrain.setHillScale(90.0f);
        // The level: a quarter of the ground lies under it.
        std::vector<float> heights;
        for (int j = 0; j < 40; ++j)
            for (int i = 0; i < 40; ++i) heights.push_back(terrain.heightAt(-190.0f + 10.0f * i, -190.0f + 10.0f * j));
        std::sort(heights.begin(), heights.end());
        const float level = heights[heights.size() / 4];
        auto made = std::make_unique<WaterBodyInstance>();
        WaterBodyInstance *sea = made.get();
        sea->setSize({400.0f, 60.0f, 400.0f});
        sea->setPosition({0.0f, level - 30.0f, 0.0f});
        sea->setWindSpeed(12.0f);
        sea->setUseTerrain(true);
        world.addChild(std::move(made));
        for (int tick = 0; tick < 4; ++tick) simulation.step();
        check(sea->terrain() == &terrain, "the water finds the Terrain");

        int wetCells = 0, dryCells = 0;
        float deepest = 0.0f;
        double shallowWorst = 0.0; // largest wave over water shallower than 0.5 m, as a share of its depth
        float deepWave = 0.0f;
        for (int step = 0; step < 6; ++step) {
            sea->advance(1.7f);
            for (int j = 0; j < 80; ++j)
                for (int i = 0; i < 80; ++i) {
                    const float x = -195.0f + 5.0f * i, z = -195.0f + 5.0f * j;
                    const float depth = sea->depthAt(x, z);
                    const float rise = sea->surfaceHeight(x, z) - sea->restLevel();
                    if (depth <= 0.0f) {
                        ++dryCells;
                        check(std::abs(rise) < 1.0e-5f, "no waves on dry ground");
                    } else {
                        ++wetCells;
                        deepest = std::max(deepest, depth);
                        if (depth < 0.5f) shallowWorst = std::max(shallowWorst, static_cast<double>(std::abs(rise) / depth));
                        if (depth > 6.0f) deepWave = std::max(deepWave, std::abs(rise));
                    }
                }
        }
        std::cout << "  beach: level " << level << ", " << wetCells << " wet / " << dryCells << " dry samples, deepest "
                  << deepest << " m, deep wave " << deepWave << " m, worst shallow wave/depth " << shallowWorst << "\n";
        check(wetCells > 200 && dryCells > 200, "the sea covers some of the ground and leaves the rest dry");
        check(shallowWorst < 0.45, "a wave over shallow water is held under the breaking limit (0.39 of the depth)");
        check(deepWave > 0.3f, "and the deep water has waves");
        check(sea->submerged({0.0f, sea->bedHeight(0.0f, 0.0f) - 0.01f, 0.0f}) == false ||
                  sea->depthAt(0.0f, 0.0f) > 0.0f, "submerged agrees with depth");

        // A river over the same ground: fed at one side, it runs downhill and
        // its volume is exact.
        World world2;
        Simulation simulation2{world2};
        WaterSystem waters2{world2, simulation2};
        auto &terrain2 = static_cast<TerrainInstance &>(world2.addChild(std::make_unique<TerrainInstance>()));
        terrain2.setSize(400.0f);
        terrain2.setHeight(24.0f);
        terrain2.setHillScale(90.0f);
        auto madeRiver = std::make_unique<WaterBodyInstance>();
        WaterBodyInstance *river = madeRiver.get();
        river->setSize({160.0f, 80.0f, 160.0f});
        river->setPosition({0.0f, terrain2.heightAt(0.0f, 0.0f) - 80.0f, 0.0f}); // starts dry
        river->setWindSpeed(0.0f);
        river->setFlow(true);
        river->setUseTerrain(true);
        river->setCellSize(2.0f);
        river->setCurrent({1.0f, 0.0f, 0.0f});
        river->setFlowRate(2.0f);
        world2.addChild(std::move(madeRiver));
        for (int tick = 0; tick < 240 * 90; ++tick) simulation2.step();
        const fluid::WaterField *field = river->field();
        check(field != nullptr, "the river has a field");
        check(field->volume() == field->initialVolume() + field->ledger(), "the river over ground keeps its volume exactly");
        // Water has gathered low: the mean ground height under the water is
        // below the mean ground of the whole footprint.
        double wetBed = 0.0, allBed = 0.0, wetWeight = 0.0;
        int all = 0;
        for (int j = 0; j < 80; ++j)
            for (int i = 0; i < 80; ++i) {
                const float x = -79.0f + 2.0f * i, z = -79.0f + 2.0f * j;
                const float bed = river->bedHeight(x, z);
                allBed += bed;
                ++all;
                const float depth = field->depthAt(x, z);
                wetBed += bed * depth;
                wetWeight += depth;
            }
        std::cout << "  river on ground: " << field->volume() << " m^3 held, mean bed under water "
                  << wetBed / std::max(wetWeight, 1.0e-9) << " vs " << allBed / all << " overall\n";
        check(field->volume() > 10.0, "the river put water on the ground");
        check(wetBed / std::max(wetWeight, 1.0e-9) < allBed / all, "the water lies in the low ground");
        std::cout << "  beach ok\n";
    }
}

int main() {
    try {
        std::cout << "waves\n";
        testWaves();
        std::cout << "height field\n";
        testField();
        std::cout << "water body\n";
        testBody();
        std::cout << "buoyancy\n";
        testFloating();
        testCurrentAndWaves();
        std::cout << "river\n";
        testRiver();
        std::cout << "beach\n";
        testBeach();
    } catch (const std::exception &error) {
        std::cerr << "WaterTest FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "WaterTest passed\n";
    return 0;
}
