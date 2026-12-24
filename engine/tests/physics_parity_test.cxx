// Exact-path parity checks for the physics performance work.
// Every section compares the shipping implementation with a frozen reference
// (tests/support/physics_reference.hxx) bit for bit in one process.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "engine/core/event.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/detail/collision.hxx"
#include "engine/physics/detail/convex.hxx"
#include "engine/physics/detail/hull_cache.hxx"
#include "engine/physics/detail/queries.hxx"
#include "engine/physics/detail/constraints.hxx"
#include "engine/physics/detail/solver_options.hxx"
#include "engine/physics/instances/physical_instance.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/part_instance.hxx"
#include "support/physics_reference.hxx"

namespace {
    using namespace york::engine;
    namespace physics = york::engine::physics;
    namespace detail = york::engine::physics::detail;

    int failures = 0;
    std::string section;

    void fail(const std::string &message) {
        if (failures++ < 25)
            std::cerr << "PhysicsParityTest[" << section << "]: " << message << '\n';
    }

    bool same(float a, float b) {
        std::uint32_t x, y;
        std::memcpy(&x, &a, 4);
        std::memcpy(&y, &b, 4);
        return x == y || (std::isnan(a) && std::isnan(b));
    }
    bool same(glm::vec3 a, glm::vec3 b) { return same(a.x, b.x) && same(a.y, b.y) && same(a.z, b.z); }
    bool same(const std::optional<detail::RayHit> &a, const std::optional<detail::RayHit> &b) {
        if (a.has_value() != b.has_value()) return false;
        return !a || (same(a->distance, b->distance) && same(a->normal, b->normal));
    }

    struct Rng {
        std::mt19937 engine;
        explicit Rng(std::uint32_t seed) : engine{seed} {}
        float uniform(float lo, float hi) { return std::uniform_real_distribution<float>{lo, hi}(engine); }
        int integer(int lo, int hi) { return std::uniform_int_distribution<int>{lo, hi}(engine); }
        glm::vec3 direction() {
            glm::vec3 v;
            do { v = {uniform(-1, 1), uniform(-1, 1), uniform(-1, 1)}; } while (glm::dot(v, v) < 1e-3f);
            return glm::normalize(v);
        }
        glm::quat rotation() { return glm::angleAxis(uniform(0.0f, 6.28f), direction()); }
    };

    enum class HullKind { Blob, Flat, Cube, Skinny, Tiny, Huge, BoneLike };

    physics::Shapes::ConvexHull makeHull(Rng &rng, HullKind kind) {
        physics::Shapes::ConvexHull hull;
        const int n = kind == HullKind::Cube ? 8 : rng.integer(4, kind == HullKind::BoneLike ? 26 : 20);
        float scale = 1.0f;
        glm::vec3 stretch{1.0f};
        if (kind == HullKind::Tiny) scale = 1e-3f;
        if (kind == HullKind::Huge) scale = 500.0f;
        if (kind == HullKind::Skinny) stretch = {1.0f, 0.02f, 0.02f};
        if (kind == HullKind::Flat) stretch = {1.0f, 1e-4f, 1.0f};
        const glm::vec3 offset{rng.uniform(-0.3f, 0.3f), rng.uniform(-0.3f, 0.3f), rng.uniform(-0.3f, 0.3f)};
        for (int i = 0; i < n; ++i) {
            glm::vec3 p;
            if (kind == HullKind::Cube)
                p = {(i & 1) ? 0.5f : -0.5f, (i & 2) ? 0.5f : -0.5f, (i & 4) ? 0.5f : -0.5f};
            else if (kind == HullKind::BoneLike)
                p = rng.direction() * rng.uniform(0.05f, 0.2f) + glm::vec3{0.0f, rng.uniform(-0.2f, 0.2f), 0.0f};
            else
                p = {rng.uniform(-1, 1), rng.uniform(-1, 1), rng.uniform(-1, 1)};
            hull.points.push_back(offset + p * stretch * scale);
        }
        return hull;
    }

    bool validHull(const physics::Shapes::ConvexHull &hull) {
        physics::Collider collider;
        collider.geometry = hull;
        try { physics::validate(collider); } catch (...) { return false; }
        return true;
    }

    // ---- 2A/2B: kernels --------------------------------------------------

    void testKernels(std::uint32_t seed) {
        section = "kernels seed " + std::to_string(seed);
        Rng rng{seed};
        std::size_t compared = 0, hits = 0, sweeps = 0, certified = 0, hulls = 0;
        const HullKind kinds[] = {HullKind::Blob, HullKind::Flat, HullKind::Cube, HullKind::Skinny,
                                  HullKind::Tiny, HullKind::Huge, HullKind::BoneLike};
        auto &counters = detail::hullCounters();
        for (int round = 0; round < 70; ++round) {
            const HullKind kind = kinds[round % 7];
            physics::Shapes::ConvexHull hull = makeHull(rng, kind);
            if (!validHull(hull)) continue;
            ++hulls;
            physics::Collider collider;
            collider.geometry = hull;
            collider.localPose = {{rng.uniform(-1, 1), rng.uniform(-1, 1), rng.uniform(-1, 1)}, rng.rotation()};
            const float far = round % 5 == 0 ? 1e4f : 0.0f; // huge coordinates
            const PFrame pose{{far + rng.uniform(-2, 2), far + rng.uniform(-2, 2), rng.uniform(-2, 2)}, rng.rotation()};
            auto cooked = detail::cookHull(hull);
            if (hull.points.size() > detail::CookedHull::kEagerPoints) detail::ensureFaces(*cooked);
            if (cooked->rayBoundCertified && cooked->sweepBoundCertified) ++certified;
            const PFrame full = compose(pose, collider.localPose);
            const PFrame inverse = full.inverse();
            for (int k = 0; k < 40; ++k) {
                const glm::vec3 target = pose.position + rng.direction() * rng.uniform(0.0f, 1.5f) * (kind == HullKind::Huge ? 400.0f : 1.0f);
                glm::vec3 direction = rng.direction();
                glm::vec3 origin = target - direction * rng.uniform(0.0f, 4.0f) * (kind == HullKind::Huge ? 400.0f : 1.0f);
                if (k % 7 == 0) origin = target;                       // starts inside / on
                if (k % 11 == 0) direction = full.rotation * glm::vec3{0, 1, 0}; // along an axis of the shape
                float maxDistance = rng.uniform(0.0f, 10.0f) * (kind == HullKind::Huge ? 400.0f : 1.0f);
                const auto expected = physics::reference::rayCastCollider(collider, pose, origin, direction, maxDistance);
                for (const detail::CookedHull *view : {static_cast<const detail::CookedHull *>(cooked.get()),
                                                       static_cast<const detail::CookedHull *>(nullptr)}) {
                    const auto got = detail::rayCastCollider(collider, pose, origin, direction, maxDistance, view);
                    if (!same(expected, got))
                        fail("ray differs, kind " + std::to_string(static_cast<int>(kind)));
                }
                ++compared;
                if (expected) {
                    ++hits;
                    // exact max distance must also agree
                    const auto edge = physics::reference::rayCastCollider(collider, pose, origin, direction, expected->distance);
                    if (!same(edge, detail::rayCastCollider(collider, pose, origin, direction, expected->distance, cooked.get())))
                        fail("ray at exact max distance differs");
                    if (cooked->rayBoundCertified) {
                        const glm::vec3 local = inverse.transformPoint(origin + direction * expected->distance);
                        const float slack = 1e-5f * (1.0f + glm::length(local)) + 6e-7f * (std::max({std::abs(origin.x), std::abs(origin.y), std::abs(pose.position.x), std::abs(pose.position.y)}) + maxDistance);
                        if (glm::any(glm::lessThan(local + glm::vec3{slack}, cooked->rayBoundMin)) ||
                            glm::any(glm::greaterThan(local - glm::vec3{slack}, cooked->rayBoundMax)))
                            fail("certified ray bound excludes a real hit, kind " + std::to_string(static_cast<int>(kind)) +
                                 " n=" + std::to_string(hull.points.size()) + " far=" + std::to_string(far) +
                                 " local=(" + std::to_string(local.x) + "," + std::to_string(local.y) + "," + std::to_string(local.z) +
                                 ") box=(" + std::to_string(cooked->rayBoundMin.x) + "," + std::to_string(cooked->rayBoundMin.y) + "," + std::to_string(cooked->rayBoundMin.z) +
                                 ")..(" + std::to_string(cooked->rayBoundMax.x) + "," + std::to_string(cooked->rayBoundMax.y) + "," + std::to_string(cooked->rayBoundMax.z) + ")");
                    }
                }
                const float radius = rng.uniform(0.01f, 0.4f) * (kind == HullKind::Huge ? 100.0f : kind == HullKind::Tiny ? 0.01f : 1.0f);
                const auto sweepExpected = physics::reference::sweepSphereCollider(collider, pose, origin, radius, direction, maxDistance);
                for (const detail::CookedHull *view : {static_cast<const detail::CookedHull *>(cooked.get()),
                                                       static_cast<const detail::CookedHull *>(nullptr)}) {
                    const auto got = detail::sweepSphereCollider(collider, pose, origin, radius, direction, maxDistance, view);
                    if (!same(sweepExpected, got))
                        fail("sweep differs, kind " + std::to_string(static_cast<int>(kind)));
                }
                ++sweeps;
                if (sweepExpected && cooked->sweepBoundCertified) {
                    const glm::vec3 local = inverse.transformPoint(origin + direction * sweepExpected->distance);
                    const float reach = radius + 1e-5f + 1e-5f * (1.0f + glm::length(local)) + 6e-7f * (std::max({std::abs(origin.x), std::abs(origin.y), std::abs(pose.position.x), std::abs(pose.position.y)}) + maxDistance);
                    if (glm::any(glm::lessThan(local + glm::vec3{reach}, cooked->sweepBoundMin)) ||
                        glm::any(glm::greaterThan(local - glm::vec3{reach}, cooked->sweepBoundMax)))
                        fail("certified sweep bound excludes a real hit, kind " + std::to_string(static_cast<int>(kind)) +
                             " far=" + std::to_string(far) + " r=" + std::to_string(radius) +
                             " local=(" + std::to_string(local.x) + "," + std::to_string(local.y) + "," + std::to_string(local.z) +
                             ") box=(" + std::to_string(cooked->sweepBoundMin.x) + "," + std::to_string(cooked->sweepBoundMin.y) + "," + std::to_string(cooked->sweepBoundMin.z) +
                             ")..(" + std::to_string(cooked->sweepBoundMax.x) + "," + std::to_string(cooked->sweepBoundMax.y) + "," + std::to_string(cooked->sweepBoundMax.z) + ")");
                }
            }
        }
        // Repeated queries on an unchanged cook do no triple classification.
        {
            Rng again{seed};
            physics::Shapes::ConvexHull hull = makeHull(again, HullKind::BoneLike);
            while (!validHull(hull)) hull = makeHull(again, HullKind::BoneLike);
            physics::Collider collider;
            collider.geometry = hull;
            auto cooked = detail::cookHull(hull);
            detail::ensureFaces(*cooked);
            const auto before = counters.tripleClassifications.load();
            for (int i = 0; i < 200; ++i)
                (void)detail::rayCastCollider(collider, PFrame{}, {0.5f, 0.2f, -3.0f}, {0, 0, 1}, 10.0f, cooked.get());
            if (counters.tripleClassifications.load() != before)
                fail("cooked queries still classify triples");
        }
        std::cout << "kernels seed " << seed << ": hulls=" << hulls << " certified=" << certified
                  << " rays=" << compared << " (hits " << hits << ") sweeps=" << sweeps << " ok\n";
    }

    // ---- 2B/2C: simulation-level queries vs brute force -------------------

    struct Scene {
        World world;
        std::unique_ptr<physics::Simulation> simulation;
        struct Item { PhysicalInstance *part; physics::BodyHandle handle; };
        std::vector<Item> items;
    };

    void testSimulationQueries(std::uint32_t seed) {
        section = "simulation queries seed " + std::to_string(seed);
        Rng rng{seed};
        Scene scene;
        scene.simulation = std::make_unique<physics::Simulation>(scene.world, physics::SimulationSettings{});
        const HullKind kinds[] = {HullKind::Blob, HullKind::Cube, HullKind::BoneLike, HullKind::Skinny, HullKind::Flat};
        for (int body = 0; body < 60; ++body) {
            auto part = std::make_unique<PhysicalInstance>();
            std::vector<physics::Collider> colliders;
            const int count = body % 4 == 3 ? 3 : 1;
            for (int c = 0; c < count; ++c) {
                physics::Collider collider;
                const int pick = rng.integer(0, 5);
                if (pick < 4) {
                    physics::Shapes::ConvexHull hull = makeHull(rng, kinds[pick]);
                    while (!validHull(hull)) hull = makeHull(rng, kinds[pick]);
                    collider.geometry = std::move(hull);
                } else if (pick == 4) {
                    collider.geometry = physics::Shapes::Box{rng.uniform(0.1f, 1), rng.uniform(0.1f, 1), rng.uniform(0.1f, 1)};
                } else {
                    collider.geometry = physics::Shapes::Capsule{0.15f, 0.4f};
                }
                collider.localPose = {{rng.uniform(-0.5f, 0.5f), rng.uniform(-0.5f, 0.5f), rng.uniform(-0.5f, 0.5f)}, rng.rotation()};
                collider.filter.group = body % 6 == 0 ? 7u : 0u;
                collider.filter.category = 1u << (body % 3);
                collider.filter.sensor = body % 13 == 12;
                colliders.push_back(std::move(collider));
            }
            part->setColliders(std::move(colliders));
            part->setBodyMode(body % 5 == 0 ? physics::BodyMode::Static : physics::BodyMode::Dynamic);
            part->setPosition({rng.uniform(-6, 6), rng.uniform(0, 3), rng.uniform(-6, 6)});
            part->setRotation(rng.rotation());
            auto *raw = part.get();
            scene.world.addChild(std::move(part));
            scene.items.push_back({raw, scene.simulation->bodyFor(*raw).value()});
        }
        std::sort(scene.items.begin(), scene.items.end(),
                  [](const Scene::Item &a, const Scene::Item &b) { return a.handle < b.handle; });

        const auto matches = [](const physics::Collider &c, physics::BodyHandle h, const physics::QueryFilter &f) {
            return h != f.ignore && (f.ignoreGroup == 0 || c.filter.group != f.ignoreGroup) &&
                   (c.filter.category & f.mask) != 0 && (f.category & c.filter.mask) != 0 &&
                   (f.includeSensors || !c.filter.sensor);
        };
        auto &counters = detail::hullCounters();
        const auto exactBefore = counters.exactHullTests.load();
        std::size_t rays = 0, hit = 0, sweepsDone = 0, overlaps = 0;
        for (int q = 0; q < 1500; ++q) {
            physics::QueryFilter filter;
            filter.mask = q % 4 == 0 ? 0b011u : ~0u;
            filter.includeSensors = q % 3 != 0;
            filter.ignoreGroup = q % 5 == 0 ? 7u : 0u;
            if (q % 7 == 0) filter.ignore = scene.items[rng.integer(0, 59)].handle;
            glm::vec3 origin{rng.uniform(-9, 9), rng.uniform(-1, 5), rng.uniform(-9, 9)};
            glm::vec3 direction = glm::normalize(rng.direction());
            const float maxDistance = rng.uniform(0.2f, 14.0f);
            if (q % 3 == 0) { // mutate a pose in between (static moved, mover moved)
                auto &item = scene.items[rng.integer(0, 59)];
                item.part->setPosition({rng.uniform(-6, 6), rng.uniform(0, 3), rng.uniform(-6, 6)});
                item.part->setRotation(rng.rotation());
            }
            // Reference: every collider, ascending (handle, index).
            std::optional<physics::QueryHit> best;
            const glm::vec3 unit = glm::normalize(direction);
            for (const auto &item : scene.items) {
                const auto *body = scene.simulation->body(item.handle);
                for (std::size_t index = 0; index < body->colliders.size(); ++index) {
                    const auto &collider = body->colliders[index];
                    if (!matches(collider, item.handle, filter)) continue;
                    const auto h = physics::reference::rayCastCollider(collider, body->worldPose, origin, unit, maxDistance);
                    if (!h || (best && (h->distance > best->distance ||
                        (h->distance == best->distance && item.handle > best->body)))) continue;
                    best = physics::QueryHit{item.handle, index, origin + unit * h->distance, h->normal, h->distance};
                }
            }
            const auto got = scene.simulation->rayCast(origin, direction, maxDistance, filter);
            ++rays;
            if (best.has_value() != got.has_value() ||
                (best && (best->body != got->body || best->colliderIndex != got->colliderIndex ||
                          !same(best->distance, got->distance) || !same(best->normal, got->normal) ||
                          !same(best->point, got->point))))
                fail("rayCast differs at query " + std::to_string(q));
            if (best) ++hit;

            // Sphere sweep.
            const float radius = rng.uniform(0.02f, 0.5f);
            std::optional<physics::QueryHit> sweepBest;
            for (const auto &item : scene.items) {
                const auto *body = scene.simulation->body(item.handle);
                for (std::size_t index = 0; index < body->colliders.size(); ++index) {
                    const auto &collider = body->colliders[index];
                    if (!matches(collider, item.handle, filter)) continue;
                    const auto h = physics::reference::sweepSphereCollider(collider, body->worldPose, origin, radius, unit, maxDistance);
                    if (!h || (sweepBest && (h->distance > sweepBest->distance ||
                        (h->distance == sweepBest->distance && item.handle > sweepBest->body)))) continue;
                    sweepBest = physics::QueryHit{item.handle, index,
                        origin + unit * h->distance - h->normal * radius, h->normal, h->distance};
                }
            }
            const auto sweepGot = scene.simulation->sweepSphere(origin, radius, direction, maxDistance, filter);
            ++sweepsDone;
            if (sweepBest.has_value() != sweepGot.has_value() ||
                (sweepBest && (sweepBest->body != sweepGot->body || sweepBest->colliderIndex != sweepGot->colliderIndex ||
                               !same(sweepBest->distance, sweepGot->distance) || !same(sweepBest->normal, sweepGot->normal) ||
                               !same(sweepBest->point, sweepGot->point))))
                fail("sweepSphere differs at query " + std::to_string(q));

            // Overlaps: every match, sorted by handle and collider.
            if (q % 4 == 0) {
                std::vector<physics::QueryHit> expected;
                const physics::Collider sphere{.geometry = physics::Shapes::Sphere{radius}};
                for (const auto &item : scene.items) {
                    const auto *body = scene.simulation->body(item.handle);
                    for (std::size_t index = 0; index < body->colliders.size(); ++index) {
                        const auto &collider = body->colliders[index];
                        if (!matches(collider, item.handle, filter)) continue;
                        detail::ShapeContact contact;
                        if (detail::intersect(sphere, PFrame{.position = origin}, collider, body->worldPose, contact))
                            expected.push_back({item.handle, index, contact.point, contact.normal, 0.0f});
                    }
                }
                const auto overlapGot = scene.simulation->overlapSphere(origin, radius, filter);
                ++overlaps;
                bool equal = expected.size() == overlapGot.size();
                for (std::size_t i = 0; equal && i < expected.size(); ++i)
                    equal = expected[i].body == overlapGot[i].body && expected[i].colliderIndex == overlapGot[i].colliderIndex &&
                            same(expected[i].point, overlapGot[i].point) && same(expected[i].normal, overlapGot[i].normal);
                if (!equal) fail("overlapSphere differs at query " + std::to_string(q));
            }
        }
        // Batched rays equal the same scalar calls, input by input.
        std::size_t batched = 0;
        for (int b = 0; b < 200; ++b) {
            physics::QueryFilter filter;
            filter.includeSensors = b % 2 == 0;
            filter.ignoreGroup = b % 3 == 0 ? 7u : 0u;
            const int count = b % 11 == 0 ? 0 : rng.integer(1, 9);
            std::vector<glm::vec3> origins;
            for (int i = 0; i < count; ++i)
                origins.push_back({rng.uniform(-9, 9), rng.uniform(-1, 5), rng.uniform(-9, 9)});
            const glm::vec3 direction = rng.direction() * rng.uniform(0.5f, 3.0f);
            const float maxDistance = rng.uniform(0.3f, 12.0f);
            std::vector<std::optional<physics::QueryHit>> batch(origins.size());
            scene.simulation->rayCastBatch(origins, direction, maxDistance, filter, batch);
            for (std::size_t i = 0; i < origins.size(); ++i) {
                const auto one = scene.simulation->rayCast(origins[i], direction, maxDistance, filter);
                ++batched;
                if (one.has_value() != batch[i].has_value() ||
                    (one && (one->body != batch[i]->body || one->colliderIndex != batch[i]->colliderIndex ||
                             !same(one->distance, batch[i]->distance) || !same(one->normal, batch[i]->normal) ||
                             !same(one->point, batch[i]->point))))
                    fail("rayCastBatch differs from scalar at batch " + std::to_string(b));
            }
        }
        bool threw = false;
        try {
            std::vector<std::optional<physics::QueryHit>> none(1);
            const glm::vec3 origin{0.0f};
            scene.simulation->rayCastBatch({&origin, 1}, {0, 0, 0}, 1.0f, {}, none);
        } catch (const std::invalid_argument &) { threw = true; }
        if (!threw) fail("zero direction batch must throw");
        std::cout << "batched rays checked: " << batched << '\n';
        std::cout << "simulation queries seed " << seed << ": rays=" << rays << " (hit " << hit << ") sweeps=" << sweepsDone
                  << " overlaps=" << overlaps << " exactHullTests=" << counters.exactHullTests.load() - exactBefore
                  << " pruned=" << counters.prunedHullTests.load() << " ok\n";
    }

    // ---- 2E: GJK/EPA with inline simplex and reused scratch --------------

    void testConvexContacts(std::uint32_t seed) {
        section = "convex seed " + std::to_string(seed);
        Rng rng{seed};
        // Spheres are left out on purpose: the frozen reference EPA does not
        // terminate in reasonable time for some deeply overlapped sphere/hull
        // pairs (found while building this test; pre-existing, see the report).
        const auto geometry = [&](int pick) -> physics::CollisionGeometry {
            if (pick == 1) pick = 0;
            switch (pick) {
                case 0: return physics::Shapes::Box{rng.uniform(0.2f, 1.0f), rng.uniform(0.2f, 1.0f), rng.uniform(0.2f, 1.0f)};
                case 1: return physics::Shapes::Sphere{rng.uniform(0.1f, 0.6f)};
                case 2: return physics::Shapes::Capsule{rng.uniform(0.1f, 0.3f), rng.uniform(0.1f, 0.6f)};
                default: {
                    physics::Shapes::ConvexHull hull = makeHull(rng, HullKind::BoneLike);
                    while (!validHull(hull)) hull = makeHull(rng, HullKind::BoneLike);
                    return hull;
                }
            }
        };
        std::size_t compared = 0, hits = 0;
        for (int i = 0; i < 6000; ++i) {
            if (std::getenv("PARITY_PROGRESS") && i % 100 == 0) std::cerr << "convex pair " << i << std::endl;
            // The engine only reaches GJK/EPA when at least one side is a hull
            // (sphere-sphere and the like have closed forms and make EPA spin).
            const auto a = geometry(rng.integer(0, 5) < 3 ? 3 : rng.integer(0, 2));
            const auto b = geometry(std::holds_alternative<physics::Shapes::ConvexHull>(a) && rng.integer(0, 1) == 0
                                        ? rng.integer(0, 3) : 3);
            const PFrame poseA{{0, 0, 0}, rng.rotation()};
            const PFrame poseB{{rng.uniform(-0.5f, 0.5f), rng.uniform(-0.5f, 0.5f), rng.uniform(-0.5f, 0.5f)}, rng.rotation()};
            for (int order = 0; order < 2; ++order) {
                const auto &first = order == 0 ? a : b;
                const auto &second = order == 0 ? b : a;
                const PFrame &fp = order == 0 ? poseA : poseB;
                const PFrame &sp = order == 0 ? poseB : poseA;
                detail::ShapeContact expected, got;
                if (std::getenv("PARITY_PROGRESS"))
                    std::cerr << "pair " << i << " order " << order << " kinds " << first.index() << "," << second.index()
                              << " points " << (std::holds_alternative<physics::Shapes::ConvexHull>(first) ? std::get<physics::Shapes::ConvexHull>(first).points.size() : 0)
                              << "," << (std::holds_alternative<physics::Shapes::ConvexHull>(second) ? std::get<physics::Shapes::ConvexHull>(second).points.size() : 0) << std::endl;
                const bool e = physics::reference::convexContact(first, fp, second, sp, expected);
                const bool g = detail::convexContact(first, fp, second, sp, got);
                ++compared;
                if (e != g || (e && (!same(expected.normal, got.normal) || !same(expected.penetration, got.penetration) ||
                                     !same(expected.point, got.point))))
                    fail("convexContact differs at pair " + std::to_string(i));
                hits += e;
            }
        }
        std::cout << "convex seed " << seed << ": pairs=" << compared << " contacts=" << hits << " ok\n";
    }

    // ---- 6C: live listener counts ------------------------------------------

    void testEventListeners() {
        section = "event listeners";
        Event<int> event;
        int calls = 0;
        if (event.hasListeners()) fail("fresh event has listeners");
        // Long toggle sequences with no events leave no listeners and bounded storage.
        for (int i = 0; i < 5000; ++i) {
            auto connection = event.connect([&](int) { ++calls; });
            if (!event.hasListeners()) fail("connected listener not counted");
            connection.disconnect();
            connection.disconnect(); // idempotent
        }
        if (event.hasListeners()) fail("disconnected listeners still counted");
        // Nested fire, connect during dispatch, disconnect during dispatch.
        Event<int>::Connection late, self;
        int order = 0, lateCalls = 0;
        self = event.connect([&](int depth) {
            ++order;
            if (depth == 0) {
                late = event.connect([&](int) { ++lateCalls; });
                event.fire(1);
                self.disconnect();
            }
        });
        event.fire(0);
        if (lateCalls != 1) fail("listener added during dispatch should run on nested fire only");
        event.fire(2);
        if (lateCalls != 2) fail("listener added during dispatch missing from later fire");
        if (!event.hasListeners()) fail("late listener should keep the event live");
        late.disconnect();
        if (event.hasListeners()) fail("all listeners disconnected but event still live");
        std::cout << "event listeners: ok (calls from toggles = " << calls << ")\n";
    }

    void testExperimentOptions() {
        section = "experiment options";
        using physics::parseSolverOptions;
        const auto none = parseSolverOptions("");
        if (none.any()) fail("empty list must select nothing");
        const auto both = parseSolverOptions("reciprocal,contact-response");
        if (!both.reciprocal || !both.contactResponse) fail("both tokens should be selected");
        for (const char *bad : {"nope", "reciprocal,reciprocal", "tree", "triangular,block", "reciprocal,", ",reciprocal"}) {
            bool threw = false;
            try { (void)parseSolverOptions(bad); } catch (const std::invalid_argument &) { threw = true; }
            if (!threw) fail(std::string{"expected a throw for '"} + bad + "'");
        }
        // The shipping simulation with and without an option stays finite and settles a stack.
        for (const std::string list : {std::string{}, std::string{"reciprocal"}, std::string{"contact-response"}}) {
            World world;
            physics::SimulationSettings settings;
            settings.experiments = list;
            physics::Simulation simulation{world, settings};
            auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{20.0f, 1.0f, 20.0f});
            floor->setPosition({0.0f, -0.5f, 0.0f});
            world.addChild(std::move(floor));
            Part *top = nullptr;
            for (int i = 0; i < 4; ++i) {
                auto box = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
                box->setPosition({0.0f, 0.5f + 1.02f * static_cast<float>(i), 0.0f});
                box->setBodyMode(physics::BodyMode::Dynamic);
                top = box.get();
                world.addChild(std::move(box));
            }
            for (int tick = 0; tick < 600; ++tick) simulation.step();
            const glm::vec3 at = top->worldPFrame().position;
            if (!std::isfinite(at.y) || at.y < 3.0f || at.y > 4.2f || std::abs(at.x) > 0.2f)
                fail("stack under '" + list + "' ended at y=" + std::to_string(at.y));
            std::cout << "stack with '" << list << "': top y=" << at.y << '\n';
        }
    }

    // Ball socket strategies against a dense double-precision reference (7C).
    void testSocketStrategies(unsigned seed) {
        section = "socket strategies";
        using physics::BodyMode;
        using physics::RigidBody;
        using ::ConstraintKind;
        std::mt19937 rng{seed};
        std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
        const auto vec = [&](float scale) { return glm::vec3{unit(rng), unit(rng), unit(rng)} * scale; };
        const auto spd = [&] {
            const glm::mat3 q = glm::mat3_cast(glm::normalize(glm::quat{1.0f + unit(rng), unit(rng), unit(rng), unit(rng)}));
            return q * glm::mat3{glm::vec3{0.2f + std::abs(unit(rng)), 0, 0}, glm::vec3{0, 0.2f + std::abs(unit(rng)), 0},
                                  glm::vec3{0, 0, 0.2f + std::abs(unit(rng))}} * glm::transpose(q);
        };
        double worstBlock = 0.0, worstTriangular = 0.0;
        for (int trial = 0; trial < 200; ++trial) {
            RigidBody bodyA, bodyB;
            bodyA.mode = bodyB.mode = BodyMode::Dynamic;
            bodyA.inverseMass = 0.2f + std::abs(unit(rng));
            bodyB.inverseMass = 0.2f + std::abs(unit(rng));
            const glm::vec3 velocityA = vec(2.0f), spinA = vec(2.0f), velocityB = vec(2.0f), spinB = vec(2.0f);
            const glm::mat3 inertiaA = spd(), inertiaB = spd();
            const glm::vec3 centerA = vec(0.1f), centerB = vec(0.1f);
            const auto run = [&](std::uint8_t strategy, glm::vec3 &lvA, glm::vec3 &avA, glm::vec3 &lvB, glm::vec3 &avB) {
                RigidBody a = bodyA, b = bodyB;
                a.linearVelocity = velocityA; a.angularVelocity = spinA;
                b.linearVelocity = velocityB; b.angularVelocity = spinB;
                physics::detail::SolverConstraint joint;
                joint.a = &a; joint.b = &b;
                joint.kind = ConstraintKind::BallSocket;
                joint.socketStrategy = strategy;
                joint.localA.position = glm::vec3{0.5f, 0.1f, -0.2f};
                joint.localB.position = glm::vec3{-0.4f, 0.2f, 0.3f};
                physics::detail::prepareConstraint(joint, 1.0f / 240.0f, inertiaA, inertiaB, centerA, centerB);
                if (strategy != 0 && !joint.socketReady) fail("socket block should be ready");
                physics::detail::solveConstraint(joint, 1.0f / 240.0f);
                lvA = a.linearVelocity; avA = a.angularVelocity; lvB = b.linearVelocity; avB = b.angularVelocity;
                return joint;
            };
            glm::vec3 s0[4], s1[4], s2[4];
            const auto scalar = run(0, s0[0], s0[1], s0[2], s0[3]);
            run(1, s1[0], s1[1], s1[2], s1[3]);
            run(2, s2[0], s2[1], s2[2], s2[3]);
            // Triangular reproduces one ordered scalar visit.
            for (int k = 0; k < 4; ++k)
                worstTriangular = std::max(worstTriangular, static_cast<double>(glm::length(s1[k] - s0[k]) / (1.0f + glm::length(s0[k]))));
            // Block: the three rows are met exactly. Dense double solve of A x = g - Jv.
            const glm::vec3 rA = glm::vec3{0.5f, 0.1f, -0.2f} - centerA, rB = glm::vec3{-0.4f, 0.2f, 0.3f} - centerB;
            double A[3][3], rhs[3];
            for (int i = 0; i < 3; ++i) {
                const glm::vec3 n = scalar.rows[i].axis;
                const glm::vec3 la = glm::cross(rA, n), lb = glm::cross(rB, n);
                const glm::vec3 vrel = velocityB - velocityA + glm::cross(spinB, rB) - glm::cross(spinA, rA);
                rhs[i] = scalar.rows[i].target - (glm::dot(velocityB - velocityA, n) + glm::dot(spinB, lb) - glm::dot(spinA, la));
                (void)vrel;
                for (int j = 0; j < 3; ++j) {
                    const glm::vec3 m = scalar.rows[j].axis;
                    const glm::vec3 ma = glm::cross(rA, m), mb = glm::cross(rB, m);
                    A[i][j] = (bodyA.inverseMass + bodyB.inverseMass) * glm::dot(n, m) +
                              glm::dot(la, inertiaA * ma) + glm::dot(lb, inertiaB * mb);
                }
            }
            // Gaussian elimination in double.
            double M[3][4];
            for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) M[i][j] = A[i][j]; M[i][3] = rhs[i]; }
            for (int c = 0; c < 3; ++c) {
                for (int r = c + 1; r < 3; ++r) {
                    const double f = M[r][c] / M[c][c];
                    for (int k = c; k < 4; ++k) M[r][k] -= f * M[c][k];
                }
            }
            double x[3];
            for (int r = 2; r >= 0; --r) {
                double sum = M[r][3];
                for (int k = r + 1; k < 3; ++k) sum -= M[r][k] * x[k];
                x[r] = sum / M[r][r];
            }
            glm::dvec3 expectedLinearA{velocityA}, expectedLinearB{velocityB};
            for (int i = 0; i < 3; ++i) {
                expectedLinearA -= glm::dvec3{scalar.rows[i].axis} * (x[i] * bodyA.inverseMass);
                expectedLinearB += glm::dvec3{scalar.rows[i].axis} * (x[i] * bodyB.inverseMass);
            }
            worstBlock = std::max(worstBlock, glm::length(expectedLinearA - glm::dvec3{s2[0]}) / (1.0 + glm::length(expectedLinearA)));
            worstBlock = std::max(worstBlock, glm::length(expectedLinearB - glm::dvec3{s2[2]}) / (1.0 + glm::length(expectedLinearB)));
        }
        std::cout << "socket seed " << seed << ": block vs dense worst " << worstBlock << ", triangular vs scalar worst "
                  << worstTriangular << '\n';
        if (worstBlock > 2e-4) fail("block socket departs from the dense solve");
        if (worstTriangular > 2e-3) fail("triangular socket departs from one scalar visit");
    }

    // motor-ldlt against the ordinary inverse, and its fallback on a bad pivot.
    void testMotorLdlt(unsigned seed) {
        section = "motor ldlt";
        std::mt19937 rng{seed};
        std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
        const auto vec = [&](float scale) { return glm::vec3{unit(rng), unit(rng), unit(rng)} * scale; };
        const auto spd = [&] {
            const glm::mat3 q = glm::mat3_cast(glm::normalize(glm::quat{1.0f + unit(rng), unit(rng), unit(rng), unit(rng)}));
            return q * glm::mat3{glm::vec3{0.2f + std::abs(unit(rng)), 0, 0}, glm::vec3{0, 0.2f + std::abs(unit(rng)), 0},
                                  glm::vec3{0, 0, 0.2f + std::abs(unit(rng))}} * glm::transpose(q);
        };
        double worst = 0.0;
        const auto before = physics::experimentCounters().motorLdltFallbacks.load();
        // Identical inputs through both variants.
        for (int trial = 0; trial < 300; ++trial) {
            const glm::mat3 inertiaA = spd(), inertiaB = spd();
            const glm::vec3 centerA = vec(0.1f), centerB = vec(0.1f), la = vec(2.0f), aa = vec(2.0f), lb = vec(2.0f), ab = vec(2.0f);
            const float ma = 0.2f + std::abs(unit(rng)), mb = 0.2f + std::abs(unit(rng));
            glm::vec3 out[2][4];
            for (int variant = 0; variant < 2; ++variant) {
                physics::RigidBody a, b;
                a.mode = b.mode = physics::BodyMode::Dynamic;
                a.inverseMass = ma; b.inverseMass = mb;
                a.linearVelocity = la; a.angularVelocity = aa; b.linearVelocity = lb; b.angularVelocity = ab;
                b.worldPose.position = glm::vec3{0.05f, 0.0f, 0.0f};
                physics::detail::SolverConstraint joint;
                joint.a = &a; joint.b = &b;
                joint.kind = ::ConstraintKind::Motor;
                joint.stiffness = 40.0f; joint.damping = 3.0f; joint.maxForce = 1e6f; joint.maxTorque = 1e6f;
                joint.target.position = glm::vec3{0.1f, 0.0f, 0.2f};
                joint.localA.position = glm::vec3{0.2f, 0.1f, 0.0f};
                joint.motorLdlt = variant == 1;
                physics::detail::prepareConstraint(joint, 1.0f / 480.0f, inertiaA, inertiaB, centerA, centerB);
                physics::detail::solveConstraint(joint, 1.0f / 480.0f);
                out[variant][0] = a.linearVelocity; out[variant][1] = a.angularVelocity;
                out[variant][2] = b.linearVelocity; out[variant][3] = b.angularVelocity;
            }
            for (int k = 0; k < 4; ++k)
                worst = std::max(worst, static_cast<double>(glm::length(out[0][k] - out[1][k]) / (1.0f + glm::length(out[0][k]))));
        }
        const auto clean = physics::experimentCounters().motorLdltFallbacks.load();
        // A NaN inertia must fall back (and count it) rather than throw or divide through it.
        {
            physics::RigidBody a, b;
            a.mode = b.mode = physics::BodyMode::Dynamic;
            a.inverseMass = b.inverseMass = 1.0f;
            physics::detail::SolverConstraint joint;
            joint.a = &a; joint.b = &b;
            joint.kind = ::ConstraintKind::Motor;
            joint.stiffness = 40.0f; joint.damping = 3.0f; joint.maxForce = 10.0f; joint.maxTorque = 10.0f;
            joint.motorLdlt = true;
            glm::mat3 bad{1.0f};
            bad[0][0] = std::numeric_limits<float>::quiet_NaN();
            physics::detail::prepareConstraint(joint, 1.0f / 480.0f, bad, bad, glm::vec3{0.0f}, glm::vec3{0.0f});
            physics::detail::solveConstraint(joint, 1.0f / 480.0f);
        }
        const auto after = physics::experimentCounters().motorLdltFallbacks.load();
        std::cout << "motor ldlt seed " << seed << ": worst departure " << worst << ", fallbacks on good input "
                  << (clean - before) << ", on NaN " << (after - clean) << '\n';
        if (worst > 1e-4) fail("motor-ldlt departs from the ordinary inverse");
        if (clean != before) fail("a well-conditioned drive fell back");
        if (after == clean) fail("a nonfinite drive did not fall back");
    }

    // limit-test must activate exactly the rows the original atan2 path does.
    void testLimitTest(unsigned seed) {
        section = "limit test";
        std::mt19937 rng{seed};
        std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
        const float maxSwing = 0.6f, lower = -0.5f, upper = 0.4f;
        int interior = 0, rowsEqual = 0, total = 0;
        const auto before = physics::experimentCounters().swingTestsSkipped.load() +
                            physics::experimentCounters().twistTestsSkipped.load();
        for (int trial = 0; trial < 20000; ++trial) {
            // Mostly near the limits, some near the wrap and the axis.
            const float spread = (trial % 5 == 0) ? 3.0f : 0.9f;
            const glm::quat qa = glm::normalize(glm::quat{1.0f, unit(rng) * 0.2f, unit(rng) * 0.2f, unit(rng) * 0.2f});
            const glm::quat qb = glm::normalize(glm::quat{std::cos(unit(rng) * spread * 0.5f),
                std::sin(unit(rng) * spread * 0.5f), unit(rng) * 0.3f * spread, unit(rng) * 0.3f * spread});
            physics::RigidBody a, b;
            a.mode = b.mode = physics::BodyMode::Dynamic;
            a.inverseMass = b.inverseMass = 1.0f;
            a.worldPose.rotation = qa;
            b.worldPose.rotation = glm::normalize(qa * qb);
            physics::detail::SolverConstraint rows[2];
            for (int variant = 0; variant < 2; ++variant) {
                auto &joint = rows[variant];
                joint.a = &a; joint.b = &b;
                joint.kind = ::ConstraintKind::BallSocket;
                joint.limitsEnabled = true;
                joint.maxSwing = maxSwing; joint.lowerLimit = lower; joint.upperLimit = upper;
                joint.localA.position = glm::vec3{0.2f, 0.0f, 0.0f};
                joint.localB.position = glm::vec3{0.2f, 0.0f, 0.0f};
                if (variant == 1) {
                    joint.limitTest = joint.limitTrigReady = true;
                    joint.limitTrig[0] = std::sin(maxSwing); joint.limitTrig[1] = std::cos(maxSwing);
                    joint.limitTrig[2] = std::sin(lower * 0.5f); joint.limitTrig[3] = std::cos(lower * 0.5f);
                    joint.limitTrig[4] = std::sin(upper * 0.5f); joint.limitTrig[5] = std::cos(upper * 0.5f);
                }
                physics::detail::prepareConstraint(joint, 1.0f / 480.0f, glm::mat3{1.0f}, glm::mat3{1.0f},
                                                   glm::vec3{0.0f}, glm::vec3{0.0f});
            }
            ++total;
            bool same = rows[0].rowCount == rows[1].rowCount;
            for (int i = 0; same && i < rows[0].rowCount; ++i)
                same = rows[0].rows[i].axis == rows[1].rows[i].axis && rows[0].rows[i].target == rows[1].rows[i].target &&
                       rows[0].rows[i].minimum == rows[1].rows[i].minimum && rows[0].rows[i].maximum == rows[1].rows[i].maximum;
            if (same) ++rowsEqual;
            if (rows[0].rowCount == 3) ++interior;
        }
        const auto skipped = physics::experimentCounters().swingTestsSkipped.load() +
                             physics::experimentCounters().twistTestsSkipped.load() - before;
        std::cout << "limit test seed " << seed << ": " << rowsEqual << "/" << total << " identical row sets, "
                  << interior << " with no limit row, " << skipped << " atan2 tests skipped\n";
        if (rowsEqual != total) fail("limit-test changed which limit rows are active");
        if (skipped == 0) fail("limit-test never skipped a test");
    }

    // One PostSimulation (and PreSimulation) per tick, with the fixed step.
    void testTickEvents() {
        section = "tick events";
        World world;
        physics::Simulation simulation{world, {}};
        int pre = 0, post = 0;
        float total = 0.0f;
        const auto a = simulation.PreSimulation.connect([&](float) { ++pre; });
        const auto b = simulation.PostSimulation.connect([&](float dt) { ++post; total += dt; });
        for (int i = 0; i < 5; ++i) simulation.step();
        if (pre != 5 || post != 5) fail("expected 5 pre and 5 post events, got " + std::to_string(pre) + "/" + std::to_string(post));
        std::cout << "tick events: pre=" << pre << " post=" << post << " dt total=" << total << '\n';
    }

    // Far, well-conditioned rigs must reach zero exact hull tests, and repeated
    // queries on an unchanged cooked hull perform zero triple classifications.
    void testFarRigsAreRejected() {
        section = "far rigs";
        World world;
        physics::Simulation simulation{world, {}};
        Rng rng{7};
        for (int i = 0; i < 40; ++i) {
            auto part = std::make_unique<PhysicalInstance>();
            physics::Collider collider;
            physics::Shapes::ConvexHull hull = makeHull(rng, HullKind::BoneLike);
            while (!validHull(hull)) hull = makeHull(rng, HullKind::BoneLike);
            collider.geometry = std::move(hull);
            part->setColliders({collider});
            part->setBodyMode(physics::BodyMode::Dynamic);
            part->setPosition({20.0f + static_cast<float>(i) * 0.5f, 1.0f, 40.0f});
            world.addChild(std::move(part));
        }
        (void)simulation.rayCast({0, 1, 0}, {0, 0, 1}, 5.0f, {}); // flush lazy state
        auto &counters = detail::hullCounters();
        const auto exact = counters.exactHullTests.load();
        const auto triples = counters.tripleClassifications.load();
        for (int i = 0; i < 100; ++i) {
            (void)simulation.rayCast({0, 1, 0}, {0, 0, 1}, 5.0f, {});
            (void)simulation.sweepSphere({0, 1, 0}, 0.1f, {1, 0, 0}, 5.0f, {});
        }
        if (counters.exactHullTests.load() != exact) fail("far rig reached exact hull tests");
        if (counters.tripleClassifications.load() != triples) fail("repeated queries classified triples");
        std::cout << "far rigs: exact hull tests on 40 distant hulls = " << counters.exactHullTests.load() - exact
                  << " ok\n";
    }

    // hasListeners tracks live connections: nested fires, connects and
    // disconnects during dispatch, repeated disconnects, and long toggle
    // sequences with no events (dead slots must not accumulate).
    void testEventLiveConnections() {
        section = "event live connections";
        Event<int> event;
        if (event.hasListeners()) fail("fresh event reports listeners");
        auto first = event.connect([](int) {});
        if (!event.hasListeners()) fail("connected listener not counted");
        first.disconnect();
        first.disconnect();  // repeated disconnect must not under-count
        if (event.hasListeners()) fail("disconnected listener still counted");
        auto second = event.connect([](int) {});
        first.disconnect();
        if (!event.hasListeners()) fail("stale disconnect removed a live listener");

        int calls = 0, lateCalls = 0;
        Event<int>::Connection late;
        Event<int>::Connection self;
        self = event.connect([&](int) {
            ++calls;
            late = event.connect([&](int) { ++lateCalls; });  // joins the next fire
            self.disconnect();                                  // leaves during dispatch
            if (!event.hasListeners()) fail("listeners vanished mid-fire");
        });
        event.fire(1);
        if (calls != 1 || lateCalls != 0) fail("listener added during fire ran in the same fire");
        event.fire(2);
        if (calls != 1 || lateCalls != 1) fail("disconnected or late listener misfired");
        second.disconnect();
        late.disconnect();
        if (event.hasListeners()) fail("listeners remain after all disconnected");

        for (int i = 0; i < 100000; ++i) {
            auto toggled = event.connect([](int) {});
            toggled.disconnect();
        }
        if (event.hasListeners()) fail("toggle sequence left a listener");
        auto probe = event.connect([&](int) { ++calls; });
        event.fire(3);
        if (calls != 2) fail("listener lost after toggle sequence");
        probe.disconnect();

        Event<int>::Connection survivor;
        {
            Event<int> doomed;
            survivor = doomed.connect([](int) {});
        }
        survivor.disconnect();  // event already destroyed: must be safe
        if (survivor.connected()) fail("connection outlives its event");
        std::cout << "event live connections ok\n";
    }
    // ---- regressions from the 2026-12-18 review ---------------------------

    PhysicalInstance *addSpheres(World &world, std::initializer_list<std::uint32_t> groups, glm::vec3 position,
                                 physics::BodyMode mode, std::uint32_t category = 1) {
        std::vector<physics::Collider> colliders;
        for (const std::uint32_t group : groups) {
            physics::Collider collider;
            collider.geometry = physics::Shapes::Sphere{0.5f};
            collider.filter.group = group;
            collider.filter.category = category;
            colliders.push_back(collider);
        }
        auto body = std::make_unique<PhysicalInstance>();
        body->setColliders(colliders);
        body->setBodyMode(mode);
        body->setPosition(position);
        auto *raw = body.get();
        world.addChild(std::move(body));
        return raw;
    }

    // Children of one body at equal distance: the last one in authored order is reported,
    // for rays, batches and sweeps. Expected indices come from the frozen reference build
    // (PhysicsBenchmark ties).
    void testEqualDistanceChildren() {
        section = "equal distance children";
        World world;
        physics::Simulation simulation{world, {}};
        using Mode = physics::BodyMode;
        (void)addSpheres(world, {5}, {0, 0, 0}, Mode::Kinematic); // group 5 is older than the bodies below
        struct Case { PhysicalInstance *body; std::size_t collider; std::uint32_t ignoreGroup; };
        std::vector<Case> cases{
            {addSpheres(world, {1, 2, 1}, {10, 0, 0}, Mode::Kinematic), 2, 0},
            {addSpheres(world, {0, 5, 0}, {20, 0, 0}, Mode::Kinematic), 2, 0},
            {addSpheres(world, {5, 0}, {30, 0, 0}, Mode::Dynamic), 1, 0},
            {addSpheres(world, {3, 4, 3}, {40, 0, 0}, Mode::Static), 2, 0},
            {addSpheres(world, {3, 4, 3}, {50, 5, 0}, Mode::Static), 2, 0},
            {addSpheres(world, {1, 2, 1}, {60, 0, 0}, Mode::Kinematic), 1, 1},
            {addSpheres(world, {7, 7, 7}, {70, 0, 0}, Mode::Dynamic), 2, 0},
            {addSpheres(world, {2, 1}, {80, 0, 0}, Mode::Kinematic), 1, 0},
        };
        (void)addSpheres(world, {1, 2}, {80, 0, 0}, Mode::Kinematic); // same place, higher handle: loses
        cases[4].body->setPosition({50, 0, 0});                       // a static that moved
        for (const Case &c : cases) {
            const glm::vec3 origin = c.body->worldPosition() - glm::vec3{0, 0, 4};
            const glm::vec3 ahead{0, 0, 1};
            const physics::QueryFilter filter{.ignoreGroup = c.ignoreGroup};
            std::vector<glm::vec3> origins{origin, origin + glm::vec3{0.1f, 0, 0}};
            std::vector<std::optional<physics::QueryHit>> batch(origins.size());
            simulation.rayCastBatch(origins, ahead, 8.0f, filter, batch);
            const std::pair<const char *, std::optional<physics::QueryHit>> answers[] = {
                {"ray", simulation.rayCast(origin, ahead, 8.0f, filter)},
                {"batch", batch[0]},
                {"batch offset", batch[1]},
                {"sweep", simulation.sweepSphere(origin, 0.25f, ahead, 8.0f, filter)}};
            for (const auto &[name, hit] : answers) {
                const std::string where = std::string{name} + " at x=" + std::to_string(static_cast<int>(origin.x));
                if (!hit || hit->body != simulation.bodyFor(*c.body)) fail(where + " hit the wrong body");
                else if (hit->colliderIndex != c.collider)
                    fail(where + " reported collider " + std::to_string(hit->colliderIndex) + ", expected " +
                         std::to_string(c.collider));
            }
        }
        std::cout << "equal distance children: " << cases.size() << " bodies checked\n";
    }

    // Static boxes are rebuilt when a static changes, not when something else teleports.
    void testStaticRebuilds() {
        section = "static rebuilds";
        World world;
        physics::Simulation simulation{world, {}};
        auto *ground = addSpheres(world, {0}, {0, -5, 0}, physics::BodyMode::Static);
        auto *actor = addSpheres(world, {0}, {0, 5, 0}, physics::BodyMode::Dynamic);
        auto *driven = addSpheres(world, {0}, {9, 5, 0}, physics::BodyMode::Kinematic);
        simulation.step();
        const auto rebuilds = [&] { simulation.step(); return simulation.diagnostics().staticRebuilds; };
        if (rebuilds() != 0) fail("an unchanged world rebuilt its statics");
        for (int i = 0; i < 4; ++i) {
            actor->setPosition({static_cast<float>(i), 5, 0});
            driven->setPosition({9, 5, static_cast<float>(i)});
            if (rebuilds() != 0) fail("teleporting moving bodies rebuilt the statics");
        }
        actor->setMass(2.0f);
        actor->setCollisionGroup(3);
        if (rebuilds() != 0) fail("mass and group edits of a moving body rebuilt the statics");
        actor->setBodyMode(physics::BodyMode::Static);
        if (rebuilds() != 1) fail("a body becoming static did not rebuild the statics");
        actor->setBodyMode(physics::BodyMode::Dynamic);
        if (rebuilds() != 1) fail("a static becoming dynamic did not rebuild the statics");
        for (int i = 0; i < 3; ++i) { // every static move counts, not only the first
            ground->setPosition({0, -5.0f - static_cast<float>(i + 1), 0});
            if (rebuilds() != 1) fail("moving a static did not rebuild the statics once");
        }
        // And the rebuilt box is the moved one.
        ground->setPosition({0, 3.9f, 0});
        actor->setPosition({0, 4.8f, 0});
        simulation.step();
        if (simulation.diagnostics().contactPoints == 0) fail("no contact with the moved static");
        std::cout << "static rebuilds ok\n";
    }

    // Edits that keep a hull's points keep its cook, even when no other body shares it.
    void testCookReuse() {
        section = "cook reuse";
        World world;
        physics::Simulation simulation{world, {}};
        Rng rng{7};
        physics::Shapes::ConvexHull hull = makeHull(rng, HullKind::BoneLike);
        while (!validHull(hull)) hull = makeHull(rng, HullKind::BoneLike);
        physics::Collider collider;
        collider.geometry = hull;
        auto part = std::make_unique<PhysicalInstance>();
        auto *body = part.get();
        body->setColliders({collider});
        body->setBodyMode(physics::BodyMode::Dynamic);
        world.addChild(std::move(part));
        const auto ask = [&] { (void)simulation.rayCast({0, 0, -4}, {0, 0, 1}, 8.0f, {}); };
        ask();
        auto &counters = detail::hullCounters();
        const auto cooks = counters.cooks.load(), triples = counters.tripleClassifications.load();
        collider.material.friction = 0.31f;
        body->setColliders({collider});
        ask();
        body->setMass(3.0f);
        ask();
        body->setCollisionGroup(4);
        ask();
        if (counters.cooks.load() != cooks || counters.tripleClassifications.load() != triples)
            fail("a material, mass or group edit cooked the hull again");
        std::get<physics::Shapes::ConvexHull>(collider.geometry).points.front() *= 1.25f;
        body->setColliders({collider});
        ask();
        if (counters.cooks.load() != cooks + 1) fail("changed points must cook exactly once");
        std::cout << "cook reuse ok\n";
    }

    // A body created at a removed body's address inherits none of its contact impulses.
    void testImpulseIdentity() {
        section = "impulse identity";
        World world;
        physics::Simulation simulation{world, {}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{4.0f, 1.0f, 4.0f});
        floor->setPosition({0, -0.5f, 0});
        world.addChild(std::move(floor));
        int reused = 0;
        for (int round = 0; round < 64; ++round) {
            auto *first = addSpheres(world, {0}, {0, 0.49f, 0}, physics::BodyMode::Dynamic);
            simulation.step();
            if (simulation.contactImpulses(0.0f).empty()) { fail("the sphere never pressed on the floor"); break; }
            const void *address = simulation.body(simulation.bodyFor(*first).value());
            first->destroy();
            auto *second = addSpheres(world, {0}, {50, 50, 0}, physics::BodyMode::Dynamic);
            const auto handle = simulation.bodyFor(*second).value();
            reused += simulation.body(handle) == address;
            for (const auto &hit : simulation.contactImpulses(0.0f))
                if (hit.a == handle || hit.b == handle) fail("a new body inherited a removed body's impulse");
            second->destroy();
        }
        std::cout << "impulse identity: address reused in " << reused << "/64 rounds\n";
    }

    // Nor does it inherit the hold a resting body had on the removed one.
    void testGripIdentity() {
        section = "grip identity";
        World world;
        physics::Simulation simulation{world, {}};
        const auto slab = [&](glm::vec3 position) {
            auto part = std::make_unique<Part>(Part::Shape::Box, glm::vec3{4.0f, 1.0f, 4.0f});
            part->setPosition(position);
            auto *raw = part.get();
            world.addChild(std::move(part));
            return raw;
        };
        auto box = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
        box->setBodyMode(physics::BodyMode::Dynamic);
        box->setPosition({0, 0.499f, 0});
        auto *rider = box.get();
        world.addChild(std::move(box));
        auto *ground = slab({0, -0.5f, 0});
        for (int i = 0; i < 12; ++i) simulation.step();
        const physics::RigidBody *body = simulation.body(simulation.bodyFor(*rider).value());
        if (body->grips.empty()) fail("the box never took hold of the slab");
        const void *address = simulation.body(simulation.bodyFor(*ground).value());
        ground->destroy();
        auto *replacement = slab({50, -0.5f, 0});
        const bool reused = simulation.body(simulation.bodyFor(*replacement).value()) == address;
        simulation.step();
        if (!body->grips.empty()) fail("a grip on a removed body survived");
        std::cout << "grip identity ok (address reused: " << reused << ")\n";
    }

    // A rejected settings change leaves everything as it was.
    void testRejectedSettings() {
        section = "rejected settings";
        World world;
        physics::Simulation simulation{world, {.workerCount = 1}};
        auto wanted = simulation.settings();
        wanted.workerCount = 3;
        wanted.solverIterations = 11;
        wanted.experiments = "reciprocal,no-such-option";
        bool thrown = false;
        try { simulation.setSettings(wanted); } catch (const std::invalid_argument &) { thrown = true; }
        if (!thrown) fail("an unknown experiment was accepted");
        const auto &now = simulation.settings();
        if (now.workerCount != 1 || now.solverIterations == 11 || !now.experiments.empty())
            fail("a rejected change left new settings behind");
        std::cout << "rejected settings ok\n";
    }

    // reciprocal may not drop a row the ordinary effective mass would keep.
    void testReciprocalCutoff(unsigned seed) {
        section = "reciprocal cutoff";
        std::mt19937 rng{seed};
        std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
        int ordinaryRows = 0, lost = 0;
        for (int trial = 0; trial < 20000; ++trial) {
            // Both denominators sit at the 1e-10 cutoff, where rounding decides.
            physics::RigidBody a, b;
            a.mode = b.mode = physics::BodyMode::Dynamic;
            a.inverseMass = 2e-11f * (1.0f + unit(rng));
            b.inverseMass = 2e-11f * (1.0f + unit(rng));
            physics::detail::SolverConstraint joints[2];
            const glm::vec3 arm{unit(rng), unit(rng), unit(rng)};
            const float lever = 2.0f * (arm.y * arm.y + arm.z * arm.z); // about the slider axis
            const glm::mat3 inertia{(1e-10f - a.inverseMass - b.inverseMass) / lever};
            for (int variant = 0; variant < 2; ++variant) {
                auto &joint = joints[variant];
                joint.a = &a; joint.b = &b;
                joint.localA.position = arm;
                joint.localB.position = -arm;
                joint.reciprocalRows = variant == 1;
                // Scalar rows come from a motorised slider's free axis.
                joint.kind = ::ConstraintKind::Prismatic;
                joint.motorEnabled = true;
                joint.motorSpeed = 1.0f;
                joint.maxForce = 100.0f;
                physics::detail::prepareConstraint(joint, 1.0f / 480.0f, inertia, inertia, glm::vec3{0.0f}, glm::vec3{0.0f});
            }
            ordinaryRows += joints[0].rowCount;
            if (joints[1].rowCount < joints[0].rowCount) ++lost;
        }
        std::cout << "reciprocal cutoff seed " << seed << ": " << ordinaryRows << " ordinary rows, " << lost
                  << " trials lost one\n";
        if (ordinaryRows == 0) fail("the fixture produced no rows");
        if (lost != 0) fail("reciprocal dropped rows the ordinary path keeps");
    }
}

int main(int argc, char **argv) {
    std::vector<std::uint32_t> seeds{7, 17, 37};
    if (argc > 1) {
        seeds.clear();
        for (int i = 1; i < argc; ++i) seeds.push_back(static_cast<std::uint32_t>(std::stoul(argv[i])));
    }
    for (const std::uint32_t seed : seeds) {
        testKernels(seed);
        testSimulationQueries(seed);
        testConvexContacts(seed);
    }
    // Seeds whose hulls once made the penetration search grow without end.
    if (argc == 1)
        for (const std::uint32_t seed : {102u, 112u}) testConvexContacts(seed);
    testFarRigsAreRejected();
    testEventListeners();
    testEventLiveConnections();
    testEqualDistanceChildren();
    testStaticRebuilds();
    testCookReuse();
    testImpulseIdentity();
    testGripIdentity();
    testRejectedSettings();
    for (const unsigned seed : seeds) testReciprocalCutoff(seed);
    testTickEvents();
    testExperimentOptions();
    for (const unsigned seed : seeds) testSocketStrategies(seed);
    for (const unsigned seed : seeds) testMotorLdlt(seed);
    for (const unsigned seed : seeds) testLimitTest(seed);
    if (failures) {
        std::cerr << "PhysicsParityTest: " << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "PhysicsParityTest: all sections passed\n";
    return 0;
}
