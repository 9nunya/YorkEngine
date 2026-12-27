#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string_view>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "assets/gltf_importer.hxx"
#include "engine/animation/animation_clip.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/animation/animation_system.hxx"
#include "engine/animation/animator_instance.hxx"
#include "engine/animation/motion_database.hxx"
#include "engine/animation/motion_import.hxx"
#include "engine/animation/motion_matcher.hxx"
#include "engine/animation/skeleton.hxx"
#include "engine/core/world/world.hxx"
#include "engine/pack/cooked_assets.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/visual_scene.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace {
    using namespace york;
    using namespace york::engine;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    bool near(const float a, const float b, const float epsilon = 1.0e-4f) { return std::abs(a - b) <= epsilon; }
    bool near(const glm::vec3 &a, const glm::vec3 &b, const float epsilon = 1.0e-4f) {
        return near(a.x, b.x, epsilon) && near(a.y, b.y, epsilon) && near(a.z, b.z, epsilon);
    }
    // Same rotation, either sign of the double cover.
    bool near(const glm::quat &a, const glm::quat &b, const float epsilon = 1.0e-4f) {
        return std::abs(std::abs(glm::dot(a, b)) - 1.0f) <= epsilon;
    }
    std::string str(const glm::vec3 &v) {
        return "(" + std::to_string(v.x) + ", " + std::to_string(v.y) + ", " + std::to_string(v.z) + ")";
    }

    glm::vec4 xyzw(const glm::quat &q) { return {q.x, q.y, q.z, q.w}; }

    types::AnimationChannelData channel(std::string target, const types::AnimationProperty property,
                                        std::vector<float> times, std::vector<glm::vec4> values,
                                        const types::AnimationInterpolation interpolation =
                                            types::AnimationInterpolation::Linear) {
        return {std::move(target), property, interpolation, std::move(times), std::move(values)};
    }

    // A clip holding `value` on one channel of `target` for one second.
    std::shared_ptr<const AnimationClip> holdClip(std::string name, std::string target,
                                                  const types::AnimationProperty property, const glm::vec4 value) {
        types::AnimationClipData data;
        data.name = std::move(name);
        data.channels.push_back(channel(target, property, {0.0f, 1.0f}, {value, value}));
        data.rest.push_back({.target = target});
        return std::make_shared<const AnimationClip>(std::move(data));
    }

    void testSampling() {
        types::AnimationClipData data;
        data.name = "Sample";
        const glm::quat quarterY = glm::angleAxis(glm::half_pi<float>(), glm::vec3{0, 1, 0});
        data.channels.push_back(channel("A", types::AnimationProperty::Translation, {0, 1},
                                        {{0, 0, 0, 0}, {2, 0, 0, 0}}));
        data.channels.push_back(channel("B", types::AnimationProperty::Translation, {0, 1},
                                        {{0, 0, 0, 0}, {5, 0, 0, 0}}, types::AnimationInterpolation::Step));
        data.channels.push_back(channel("A", types::AnimationProperty::Rotation, {0, 1},
                                        {{0, 0, 0, 1}, xyzw(quarterY)}));
        // Cubic with flat tangents: a smoothstep from 0 to 1.
        data.channels.push_back(channel("C", types::AnimationProperty::Translation, {0, 1},
                                        {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0},
                                         {0, 0, 0, 0}, {1, 0, 0, 0}, {0, 0, 0, 0}},
                                        types::AnimationInterpolation::CubicSpline));
        const AnimationClip clip{std::move(data)};
        check(near(clip.length(), 1.0f), "clip length is the last key");
        check(clip.targets().size() == 3, "channels group by target");
        const auto *a = clip.findTarget("A");
        check(a != nullptr && a->translation && a->rotation && !a->scale, "target A has T and R");
        check(near(clip.sample(*a->translation, 0.5f).x, 1.0f), "linear translation");
        check(near(clip.sample(*a->translation, 9.0f).x, 2.0f), "clamps after the last key");
        check(near(clip.sample(*a->translation, -1.0f).x, 0.0f), "clamps before the first key");
        check(near(clip.sample(*clip.findTarget("B")->translation, 0.99f).x, 0.0f), "step holds the previous key");
        check(near(clip.sample(*clip.findTarget("B")->translation, 1.0f).x, 5.0f), "step reaches the last key");
        const glm::quat half = quatFromXyzw(clip.sample(*a->rotation, 0.5f));
        check(near(half, glm::angleAxis(glm::quarter_pi<float>(), glm::vec3{0, 1, 0})), "rotation slerps");
        check(near(clip.sample(*clip.findTarget("C")->translation, 0.5f).x, 0.5f), "cubic midpoint");
        check(near(clip.sample(*clip.findTarget("C")->translation, 0.25f).x, 0.15625f), "cubic smoothstep");

        types::AnimationClipData bad;
        bad.channels.push_back(channel("A", types::AnimationProperty::Translation, {1, 0},
                                       {{0, 0, 0, 0}, {1, 0, 0, 0}}));
        bool rejected = false;
        try { AnimationClip{std::move(bad)}; } catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "unsorted key times are rejected");
    }

    void testTrack() {
        const auto clip = holdClip("Hold", "A", types::AnimationProperty::Translation, {1, 0, 0, 0});
        AnimationTrack track{clip, "Hold"};
        int stopped = 0, looped = 0, ended = 0;
        auto c1 = track.Stopped.connect([&] { ++stopped; });
        auto c2 = track.DidLoop.connect([&] { ++looped; });
        auto c3 = track.Ended.connect([&] { ++ended; });

        track.play(0.0f);
        check(track.isPlaying() && near(track.weightCurrent(), 1.0f), "zero fade snaps the weight");
        track.advance(0.25f);
        check(near(track.timePosition(), 0.25f), "time advances");
        track.setLooped(true);
        track.advance(1.0f);
        check(near(track.timePosition(), 0.25f), "looped time wraps");
        track.firePendingEvents();
        check(looped == 1, "DidLoop fires once per wrap");

        track.stop(0.5f);
        check(!track.isPlaying(), "stop ends playing at once");
        track.advance(0.25f);
        check(near(track.weightCurrent(), 0.5f), "fade out is linear");
        track.advance(0.25f);
        check(track.idle(), "faded out");
        track.firePendingEvents();
        check(stopped == 1 && ended == 1, "Stopped and Ended fire after the fade");

        AnimationTrack once{clip, "Once"};
        once.play(0.2f);
        check(near(once.weightCurrent(), 0.0f), "fade in starts from zero");
        once.advance(0.1f);
        check(near(once.weightCurrent(), 0.5f), "fade in is linear");
        once.advance(5.0f);
        check(!once.isPlaying() && near(once.timePosition(), 1.0f), "non-looped clip holds its end and stops");
    }

    struct Rig {
        World world;
        AnimationSystem system{world};
        Instance *root{};
        AnimatorInstance *animator{};

        Rig() {
            root = &world.addChild(std::make_unique<Instance>(std::vector<ClassAttribute>{}, InstanceType::Nothing, "Rig"));
            animator = static_cast<AnimatorInstance *>(&root->addChild(std::make_unique<AnimatorInstance>()));
        }
    };

    void testPriorityBlending() {
        Rig rig;
        auto &part = static_cast<Part &>(rig.root->addChild(std::make_unique<Part>()));
        part.setName("A");
        const auto idleClip = holdClip("Idle", "A", types::AnimationProperty::Translation, {1, 0, 0, 0});
        const auto actionClip = holdClip("Action", "A", types::AnimationProperty::Translation, {0, 0, 4, 0});
        auto idle = rig.animator->loadAnimation(idleClip);
        auto action = rig.animator->loadAnimation(actionClip);
        idle->setLooped(true);
        action->setLooped(true);
        idle->setPriority(AnimationPriority::Idle);
        action->setPriority(AnimationPriority::Action);
        idle->play(0.0f);
        action->play(0.0f, 0.5f);
        rig.system.update(0.1f);
        // Action takes half; Idle gets all of the remaining half.
        check(near(part.localPFrame().position, {0.5f, 0.0f, 2.0f}),
              "priority blend, got " + str(part.localPFrame().position));

        action->adjustWeight(1.0f, 0.0f);
        rig.system.update(0.1f);
        check(near(part.localPFrame().position, {0.0f, 0.0f, 4.0f}), "full weight on top hides lower priorities");

        // Two tracks in one priority share by weight; total under 1 lets the
        // base (the part's own position) through.
        action->setPriority(AnimationPriority::Idle);
        action->adjustWeight(0.25f, 0.0f);
        idle->adjustWeight(0.25f, 0.0f);
        rig.system.update(0.1f);
        // Shares 0.25 each of (0,0,4) and (1,0,0); 0.5 of the base (0,0,0).
        check(near(part.localPFrame().position, {0.25f, 0.0f, 1.0f}),
              "same-priority weighted blend, got " + str(part.localPFrame().position));

        action->stop(0.0f);
        idle->stop(0.0f);
        rig.system.update(0.1f);
        check(near(part.localPFrame().position, {0.0f, 0.0f, 0.0f}), "release restores the base");
    }

    void testMotor() {
        Rig rig;
        auto &motor = static_cast<MotorConstraint &>(rig.root->addChild(std::make_unique<MotorConstraint>("Elbow")));
        const PFrame scripted{{0.0f, 1.0f, 0.0f}, glm::quat{1, 0, 0, 0}};
        motor.setTarget(scripted);
        const glm::quat bend = glm::angleAxis(glm::half_pi<float>(), glm::vec3{1, 0, 0});
        auto track = rig.animator->loadAnimation(
            holdClip("Bend", "Elbow", types::AnimationProperty::Rotation, xyzw(bend)));
        track->setLooped(true);
        track->play(0.0f);
        rig.system.update(0.1f);
        check(near(motor.target().rotation, bend), "motor follows the clip's rotation from rest");
        check(near(motor.target().position, scripted.position), "rotation-only clip keeps the scripted offset");

        track->adjustWeight(0.5f, 0.0f);
        rig.system.update(0.1f);
        check(near(motor.target().rotation, glm::angleAxis(glm::quarter_pi<float>(), glm::vec3{1, 0, 0})),
              "half weight blends toward the motor's own target");

        track->adjustWeight(1.0f, 0.0f);
        rig.animator->setClipRotation(glm::angleAxis(glm::pi<float>(), glm::vec3{0, 1, 0}));
        rig.system.update(0.1f);
        check(near(motor.target().rotation, glm::angleAxis(glm::half_pi<float>(), glm::vec3{-1, 0, 0})),
              "ClipRotation turns the clip's axes into the rig's");

        track->stop(0.0f);
        rig.system.update(0.1f);
        check(near(motor.target().rotation, scripted.rotation) && near(motor.target().position, scripted.position),
              "releasing a motor restores the script's target");
    }

    // Review regressions: moving or shadowing a sink mid-animation must give
    // it back its base, and a nested rig with its own Animator is left alone.
    void testSinkChanges() {
        {
            // A Part moved between sub-folders of the rig while animated.
            Rig rig;
            auto &left = rig.root->addChild(std::make_unique<Instance>(std::vector<ClassAttribute>{}, InstanceType::Nothing, "L"));
            auto &right = rig.root->addChild(std::make_unique<Instance>(std::vector<ClassAttribute>{}, InstanceType::Nothing, "R"));
            auto &part = static_cast<Part &>(left.addChild(std::make_unique<Part>()));
            part.setName("A");
            part.setPosition({5, 0, 0});
            auto track = rig.animator->loadAnimation(holdClip("Move", "A", types::AnimationProperty::Translation, {1, 0, 0, 0}));
            track->setLooped(true);
            track->play(0.0f);
            rig.system.update(0.1f);
            check(near(part.localPFrame().position, {1, 0, 0}), "the part is animated");
            right.reparentChild(part);
            rig.system.update(0.1f);
            check(near(part.localPFrame().position, {1, 0, 0}), "a moved part is animated again");
            track->stop(0.0f);
            rig.system.update(0.1f);
            check(near(part.localPFrame().position, {5, 0, 0}),
                  "a part moved within the rig returns to its own position, got " + str(part.localPFrame().position));
        }
        {
            // A motor appearing under a Part's name takes over; the Part is restored.
            Rig rig;
            auto &part = static_cast<Part &>(rig.root->addChild(std::make_unique<Part>()));
            part.setName("Head");
            part.setPosition({0, 2, 0});
            auto track = rig.animator->loadAnimation(holdClip("Nod", "Head", types::AnimationProperty::Translation, {0, 3, 0, 0}));
            track->setLooped(true);
            track->play(0.0f);
            rig.system.update(0.1f);
            check(near(part.localPFrame().position, {0, 3, 0}), "the Part is animated before the motor exists");
            rig.root->addChild(std::make_unique<MotorConstraint>("Head"));
            rig.system.update(0.1f);
            check(near(part.localPFrame().position, {0, 2, 0}),
                  "a Part shadowed by a motor of the same name returns to its position, got " + str(part.localPFrame().position));
        }
        {
            // A carried character with its own Animator is not posed by the carrier's.
            Rig rig;
            auto &carried = rig.root->addChild(std::make_unique<Instance>(std::vector<ClassAttribute>{}, InstanceType::Nothing, "NPC"));
            carried.addChild(std::make_unique<AnimatorInstance>());
            auto &hips = static_cast<Part &>(carried.addChild(std::make_unique<Part>()));
            hips.setName("Hips");
            auto track = rig.animator->loadAnimation(holdClip("Walk", "Hips", types::AnimationProperty::Translation, {0, 9, 0, 0}));
            track->setLooped(true);
            track->play(0.0f);
            rig.system.update(0.1f);
            check(near(hips.localPFrame().position, {0, 0, 0}), "an Animator does not reach into a rig with its own Animator");
        }
    }

    void testCamera() {
        Rig rig;
        auto &camera = static_cast<CameraInstance &>(rig.root->addChild(std::make_unique<CameraInstance>("Shot")));
        const float before = camera.fieldOfViewRadians();
        types::AnimationClipData data;
        data.name = "Dolly";
        data.channels.push_back(channel("Shot", types::AnimationProperty::Translation, {0, 2},
                                        {{0, 0, 0, 0}, {0, 0, -10, 0}}));
        data.channels.push_back(channel("Shot", types::AnimationProperty::FieldOfView, {0, 2},
                                        {{0.5f, 0, 0, 0}, {1.0f, 0, 0, 0}}));
        auto track = rig.animator->loadAnimation(std::make_shared<const AnimationClip>(std::move(data)));
        track->play(0.0f);
        rig.system.update(1.0f);
        check(near(camera.localPFrame().position, {0, 0, -5}), "camera follows its transform track");
        check(near(camera.fieldOfViewRadians(), 0.75f), "camera follows its field of view track");
        rig.system.update(5.0f); // past the end: stops, fades out over 0.1 s
        rig.system.update(1.0f);
        check(near(camera.fieldOfViewRadians(), before), "field of view is restored after the shot");
    }

    void testSkinning(const types::VisualAssetBundle &bundle) {
        check(bundle.skins.size() == 1 && bundle.skins[0].joints.size() == 2, "SimpleSkin has one two-joint skin");
        check(bundle.skins[0].joints[1].parent == 0u, "joint hierarchy is read");
        check(bundle.meshes.size() == 1 && bundle.meshes[0].skin.size() == bundle.meshes[0].vertices.size(),
              "skin influences are parallel to vertices");
        for (const auto &influence : bundle.meshes[0].skin)
            check(near(influence.weights.x + influence.weights.y + influence.weights.z + influence.weights.w, 1.0f),
                  "weights are normalized");
        check(bundle.objects.size() == 1 && bundle.objects[0].skinIndex == 0u, "mesh node references its skin");
        check(bundle.animations.size() == 1 && bundle.animations[0].channels.size() == 1, "one rotation channel");
        const std::string jointName = bundle.skins[0].joints[1].name;
        check(bundle.animations[0].channels[0].target == jointName, "channel targets the joint by name");

        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(bundle.skins[0]);
        source->vertices = bundle.meshes[0].vertices;
        source->influences = bundle.meshes[0].skin;

        Rig rig;
        auto &mesh = static_cast<MeshPartInstance &>(
            rig.root->addChild(std::make_unique<MeshPartInstance>(render::MeshId{1}, "Body")));
        mesh.setSkin(source);
        // glTF skinning: v' = sum_j w_j * (jointGlobal_j * inverseBind_j) * v.
        // This file's bind pose sits half a unit off its rest pose (its
        // inverse binds are translate(-0.5, -1, 0)), so compare with the
        // formula computed here, not with the bind-pose vertices.
        const auto reference = [&](const std::size_t vertex) {
            glm::vec3 result{0.0f};
            for (int slot = 0; slot < 4; ++slot) {
                const float weight = source->influences[vertex].weights[slot];
                if (weight <= 0.0f) continue;
                const uint32_t j = source->influences[vertex].joints[slot];
                result += weight * glm::vec3{mesh.jointModelMatrix(j) * bundle.skins[0].joints[j].inverseBind *
                                             glm::vec4{source->vertices[vertex].position, 1.0f}};
            }
            return result;
        };
        const render::RenderItem rest = mesh.visualTransform();
        check(rest.deformedVertices.size() == source->vertices.size(), "deformed vertices are produced");
        for (std::size_t i = 0; i < source->vertices.size(); ++i)
            check(near(rest.deformedVertices[i].position, reference(i)),
                  "rest skinning matches the glTF formula at vertex " + std::to_string(i));

        auto clip = std::make_shared<const AnimationClip>(bundle.animations[0]);
        auto track = rig.animator->loadAnimation(clip);
        track->setLooped(true);
        track->play(0.0f);
        const float time = clip->length() * 0.3f;
        rig.system.update(time);
        rig.system.prepareRender();
        const uint32_t joint = *mesh.findJoint(jointName);
        const glm::quat expected = quatFromXyzw(clip->sample(*clip->findTarget(jointName)->rotation, time));
        check(near(mesh.jointLocal(joint).rotation, expected), "the joint takes the clip's rotation");
        check(!near(expected, glm::quat{1, 0, 0, 0}, 1.0e-3f), "the sample time is away from rest");
        bool moved = false;
        const render::RenderItem posed = mesh.visualTransform();
        for (std::size_t i = 0; i < source->vertices.size(); ++i)
            if (source->influences[i].weights[0] < 0.5f &&
                !near(posed.deformedVertices[i].position, source->vertices[i].position, 1.0e-3f))
                moved = true;
        check(moved, "vertices bound to the animated joint move");
        for (std::size_t i = 0; i < source->vertices.size(); ++i)
            check(near(posed.deformedVertices[i].position, reference(i)),
                  "posed skinning matches the glTF formula at vertex " + std::to_string(i));
        const PFrame world = mesh.jointWorldPFrame(joint);
        check(near(world.rotation, expected), "joint world frame follows the pose (identity parents)");

        track->stop(0.0f);
        rig.system.update(0.1f);
        check(near(mesh.jointLocal(joint).rotation, source->skeleton->rest(joint).rotation),
              "a released joint returns to rest");
    }

    // An Animator parented straight to the skinned MeshPart poses it.
    void testAnimatorOnMesh(const types::VisualAssetBundle &bundle) {
        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(bundle.skins[0]);
        source->vertices = bundle.meshes[0].vertices;
        source->influences = bundle.meshes[0].skin;
        World world;
        AnimationSystem system{world};
        auto &mesh = static_cast<MeshPartInstance &>(
            world.addChild(std::make_unique<MeshPartInstance>(render::MeshId{1}, "Body")));
        mesh.setSkin(source);
        auto &animator = static_cast<AnimatorInstance &>(mesh.addChild(std::make_unique<AnimatorInstance>()));
        auto clip = std::make_shared<const AnimationClip>(bundle.animations[0]);
        const std::string jointName = bundle.skins[0].joints[1].name;
        auto track = animator.loadAnimation(clip);
        track->setLooped(true);
        track->play(0.0f);
        const float time = clip->length() * 0.3f;
        system.update(time);
        const glm::quat expected = quatFromXyzw(clip->sample(*clip->findTarget(jointName)->rotation, time));
        check(near(mesh.jointLocal(*mesh.findJoint(jointName)).rotation, expected),
              "an Animator under the MeshPart itself drives its joints");
    }

    // Interleaved edits and parent-chain reads give what a fresh full evaluation gives, bit for bit.
    void testIncrementalJointMatrices() {
        types::SkinData skin;
        skin.name = "Chain";
        skin.skeletonRoot = glm::mat4_cast(glm::angleAxis(0.3f, glm::vec3{0, 1, 0}));
        constexpr int kJoints = 24;
        for (int i = 0; i < kJoints; ++i) {
            decltype(skin.joints)::value_type joint;
            joint.name = "J" + std::to_string(i);
            if (i > 0) joint.parent = static_cast<std::uint32_t>((i - 1) / 2); // a binary tree
            joint.translation = {0.1f * static_cast<float>(i), 0.5f, 0};
            joint.inverseBind = glm::mat4{1.0f};
            skin.joints.push_back(joint);
        }
        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(skin);
        source->vertices = {types::Vertex{{0, 0, 0}, {0, 0, 1}, {0, 0}, {1, 0, 0, 1}}};
        source->influences = {{.joints = {0, 0, 0, 0}, .weights = {1, 0, 0, 0}}};
        MeshPartInstance mesh{render::MeshId{1}, "Chain"};
        mesh.setSkin(source);
        std::uint32_t state = 12345;
        const auto next = [&state] { state = state * 1664525u + 1013904223u; return (state >> 8) & 0xffff; };
        std::vector<JointTransform> locals = source->skeleton->restPose();
        std::vector<glm::mat4> fresh(kJoints);
        int reads = 0;
        for (int step = 0; step < 4000; ++step) {
            const std::uint32_t edited = next() % kJoints;
            JointTransform local = locals[edited];
            local.rotation = glm::angleAxis(static_cast<float>(next() % 628) * 0.01f, glm::vec3{0, 0, 1});
            local.translation.y += static_cast<float>(next() % 5) * 0.01f;
            mesh.setJointLocal(edited, local);
            locals[edited] = local;
            if (next() % 7 == 0) {
                mesh.resetPose();
                locals = source->skeleton->restPose();
            }
            // A partial read must leave the other dirty joints pending, not stale.
            const int reading = 1 + static_cast<int>(next() % 3);
            for (int r = 0; r < reading; ++r) {
                const std::uint32_t joint = next() % kJoints;
                source->skeleton->modelMatrices(locals, fresh);
                const glm::mat4 got = mesh.jointModelMatrix(joint);
                if (std::memcmp(&got, &fresh[joint], sizeof got) != 0)
                    throw std::runtime_error("partial joint matrix differs from a fresh evaluation at step " + std::to_string(step));
                ++reads;
            }
            if (step % 50 == 0) {
                // Skinning pulls every matrix current.
                (void)mesh.visualTransform();
                source->skeleton->modelMatrices(locals, fresh);
                for (std::uint32_t joint = 0; joint < kJoints; ++joint) {
                    const glm::mat4 got = mesh.jointModelMatrix(joint);
                    if (std::memcmp(&got, &fresh[joint], sizeof got) != 0)
                        throw std::runtime_error("bulk joint matrix differs from a fresh evaluation at step " + std::to_string(step));
                }
            }
        }
        std::cout << "incremental joint matrices: " << reads << " partial reads equal fresh evaluation\n";
    }

    // A three-joint arm under a rotated Armature, bound at rest (inverse
    // binds are the exact inverses of the rest globals): rest must give the
    // bind pose back, and bending the elbow must move only the forearm.
    void testBindPose() {
        types::SkinData skin;
        skin.name = "Arm";
        skin.skeletonRoot = glm::mat4_cast(glm::angleAxis(0.7f, glm::normalize(glm::vec3{1, 2, 3}))) *
                            glm::scale(glm::mat4{1.0f}, glm::vec3{2.0f});
        const glm::quat twist = glm::angleAxis(0.4f, glm::vec3{0, 0, 1});
        // Listed child-first: evaluation must not depend on source order.
        skin.joints = {
            {.name = "Forearm", .parent = 1u, .translation = {0, 1, 0}},
            {.name = "Upper", .parent = 2u, .translation = {0, 1, 0}, .rotation = twist},
            {.name = "Shoulder", .translation = {1, 0, 0}},
        };
        const glm::mat4 shoulder = skin.skeletonRoot * glm::translate(glm::mat4{1.0f}, {1, 0, 0});
        const glm::mat4 upper = shoulder * glm::translate(glm::mat4{1.0f}, {0, 1, 0}) * glm::mat4_cast(twist);
        const glm::mat4 forearm = upper * glm::translate(glm::mat4{1.0f}, {0, 1, 0});
        skin.joints[0].inverseBind = glm::inverse(forearm);
        skin.joints[1].inverseBind = glm::inverse(upper);
        skin.joints[2].inverseBind = glm::inverse(shoulder);

        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(skin);
        const auto vertex = [](const glm::vec3 p) {
            return types::Vertex{p, {0, 0, 1}, {0, 0}, {1, 0, 0, 1}};
        };
        source->vertices = {vertex({1, 2, 3}), vertex({-2, 0.5f, 4}), vertex({0.25f, -1, 0})};
        source->indices = {0, 1, 2};
        source->influences = {
            {.joints = {0, 0, 0, 0}, .weights = {1, 0, 0, 0}},
            {.joints = {1, 0, 0, 0}, .weights = {0.5f, 0.5f, 0, 0}},
            {.joints = {2, 0, 0, 0}, .weights = {1, 0, 0, 0}},
        };
        MeshPartInstance mesh{render::MeshId{1}, "Arm"};
        mesh.setSkin(source);
        const render::RenderItem rest = mesh.visualTransform();
        for (std::size_t i = 0; i < source->vertices.size(); ++i)
            check(near(rest.deformedVertices[i].position, source->vertices[i].position, 1.0e-4f),
                  "bound at rest, skinning reproduces the bind pose at vertex " + std::to_string(i) +
                      ": got " + str(rest.deformedVertices[i].position));

        JointTransform bent = mesh.jointLocal(0);
        bent.rotation = glm::angleAxis(1.0f, glm::vec3{1, 0, 0});
        mesh.setJointLocal(0, bent);
        mesh.updateSkinning();
        const render::RenderItem posed = mesh.visualTransform();
        check(!near(posed.deformedVertices[0].position, source->vertices[0].position, 1.0e-3f),
              "a forearm vertex follows the elbow");
        check(near(posed.deformedVertices[2].position, source->vertices[2].position, 1.0e-4f),
              "a shoulder vertex ignores the elbow");

        // A stain lands in model space, snapped onto the nearest deformed
        // vertex and 2 mm outside it along its (posed) normal.
        check(mesh.stainSurface() == 0 && mesh.visualTransform().stainSurface == 0, "no stain surface before a stain");
        const glm::vec3 posedVertex = mesh.visualTransform().deformedVertices[0].position;
        const glm::vec3 posedNormal = glm::normalize(mesh.visualTransform().deformedVertices[0].normal);
        const glm::vec3 point = mesh.skinVertexWorldPFrame(0).position + glm::vec3{0.01f, 0.0f, 0.0f};
        mesh.stain(point, 0.05f, {0.4f, 0.02f, 0.03f}, 0.8f, 0.9f);
        check(mesh.stainSurface() != 0 && mesh.pendingStains().size() == 1, "a stain is queued");
        const render::StainImpact &impact = mesh.pendingStains()[0];
        check(near(impact.localPoint, posedVertex + posedNormal * 0.002f, 1.0e-4f),
              "the stain is snapped onto the skin: " + str(impact.localPoint));
        check(impact.radius == 0.05f && impact.amount == 0.8f && impact.wetness == 0.9f, "stain parameters kept");
        const render::RenderItem stained = mesh.visualTransform();
        check(stained.stainSurface == mesh.stainSurface() && stained.stainResolution == 512 &&
              std::abs(stained.stainAbsorbency - 0.15f) < 1e-6f && stained.stainImpacts.empty(),
              "the cached item carries the surface and defaults, never the impacts");
        std::vector<render::StainImpact> taken;
        check(!mesh.takeStains(taken) && taken.size() == 1 && mesh.pendingStains().empty(), "stains are taken once");
        mesh.clearStains();
        check(mesh.stainClearPending() && mesh.takeStains(taken) && !mesh.stainClearPending(), "a clear is taken once");
        bool threw = false;
        try { mesh.stain(point, 0.05f, {1.5f, 0.0f, 0.0f}); } catch (const std::invalid_argument &) { threw = true; }
        check(threw, "a stain colour outside 0..1 is rejected");
        mesh.setStainResolution(0);
        mesh.stain(point, 0.05f, {0.4f, 0.02f, 0.03f});
        check(mesh.pendingStains().empty(), "StainResolution 0 turns stains off");

        // Wounds are laid on the resting shape, whatever the pose.
        {
            const auto sheet = std::make_shared<const render::WoundSheet>();
            const MeshPartInstance::Wound wound{.vertex = 0, .size = {0.1f, 0.2f}, .relief = 0.004f};
            const std::array resolution{256u};
            mesh.setWounds(sheet, {&wound, 1}, resolution);
            const auto first = mesh.visualTransform().wounds;
            check(first && first->surfaces.size() == 1 && first->surfaces[0].marks.size() == 1 && !first->surfaces[0].indices.empty(),
                  "a wound marks the triangles round it");
            const render::WoundMark &mark = first->surfaces[0].marks[0];
            check(near(mark.centre, source->vertices[0].position * mesh.size(), 1.0e-4f), "it is centred on the resting vertex: " + str(mark.centre));
            check(std::abs(glm::dot(mark.across, mark.down)) < 1.0e-4f && std::abs(glm::length(mark.down) - 1.0f) < 1.0e-4f, "its axes are square");
            mesh.setWounds(sheet, {&wound, 1}, resolution);
            check(mesh.wounds()->revision > first->revision && mesh.wounds()->surface == first->surface, "a change is a new revision");
            bool refused = false;
            const MeshPartInstance::Wound outside{.vertex = 1u << 30, .size = {0.1f, 0.1f}};
            try { mesh.setWounds(sheet, {&outside, 1}, resolution); } catch (const std::out_of_range &) { refused = true; }
            check(refused, "a vertex the mesh has not got is refused");
            mesh.setWounds(nullptr, {}, resolution);
            check(!mesh.visualTransform().wounds, "no sheet clears them");
        }
        mesh.resetPose();
        mesh.updateSkinning();

        // A garment 2 cm outside vertex 0 (along its +Z normal) hides it, and
        // only it; showing the garment's skin again restores it.
        auto cloth = std::make_shared<SkinnedMeshSource>(*source);
        // A small triangle 2 cm out over vertex 0 only.
        cloth->vertices = {vertex({0.99f, 1.99f, 3.02f}), vertex({1.02f, 1.99f, 3.02f}), vertex({0.99f, 2.02f, 3.02f})};
        cloth->influences = {source->influences[0], source->influences[0], source->influences[0]};
        cloth->indices = {0, 1, 2};
        MeshPartInstance garment{render::MeshId{2}, "Sleeve"};
        garment.setSkin(cloth);
        const std::size_t hidden = mesh.hideUnder(garment, 0.05f);
        mesh.updateSkinning();
        const auto &colors = mesh.visualTransform().deformedVertices;
        check(mesh.skinVertexHidden(0) && !mesh.skinVertexHidden(1) && !mesh.skinVertexHidden(1u << 30), "hidden skin can be asked for by vertex");
        check(hidden == 1 && mesh.hiddenVertexCount() == 1, "a garment hides exactly the skin it covers: " +
              std::to_string(hidden));
        check(colors[0].color.a < 0.0f && colors[1].color.a > 0.0f && colors[2].color.a > 0.0f,
              "hidden skin carries the negative-alpha flag, the rest does not");
        MeshPartInstance far{render::MeshId{3}, "Far"};
        auto distant = std::make_shared<SkinnedMeshSource>(*cloth);
        // The same triangle 20 cm out, and one behind the skin.
        distant->vertices = {vertex({0.99f, 1.99f, 3.2f}), vertex({1.02f, 1.99f, 3.2f}), vertex({0.99f, 2.02f, 3.2f}),
                             vertex({0.99f, 1.99f, 2.9f}), vertex({1.02f, 1.99f, 2.9f}), vertex({0.99f, 2.02f, 2.9f})};
        distant->influences.assign(6, source->influences[0]);
        distant->indices = {0, 1, 2, 3, 4, 5};
        far.setSkin(distant);
        check(mesh.hideUnder(far, 0.05f) == 0, "garment surface beyond reach, or inside the skin, hides nothing");
        mesh.showHidden(&garment);
        check(mesh.visualTransform().deformedVertices[0].color.a > 0.0f && mesh.hiddenVertexCount() == 0,
              "taking the garment off shows its skin again");
    }

    // Stains reach the frame through VisualScene::takeStains: attached to
    // the item for one frame, in the part's model space (Size included),
    // queued while the part is not drawn, and settable from Luau.
    void testIncrementalDrawPackets() {
        World world;
        VisualScene scene{world};
        auto rigidOwner = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
        auto liveOwner = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
        auto *rigid = rigidOwner.get();
        auto *live = liveOwner.get();
        rigid->setBodyMode(physics::BodyMode::Static);
        live->setBodyMode(physics::BodyMode::Dynamic);
        world.addChild(std::move(rigidOwner));
        world.addChild(std::move(liveOwner));
        std::vector<render::RenderItem> a, b;
        std::uint64_t av = 0, bv = 0;
        scene.copyRenderItems(a, av);
        scene.copyRenderItems(b, bv);
        check(a.size() == 2 && b.size() == 2, "two complete draw packets");
        const auto original = scene.packetRevision();
        a.push_back({}); // frame-only terrain suffix does not persist to next frame
        live->setPosition({2, 0, 0});
        scene.copyRenderItems(a, av);
        check(a.size() == 2 && a[1].worldTransform[3].x == 2.0f, "live moved item and clipped terrain tail");
        if (scene.usePersistentPackets())
            check(original == scene.packetRevision(), "moving a live slot did not invalidate static packets");
        check(b[1].worldTransform[3].x != 2.0f, "the other render slot still owns its old packet");
        rigid->setColor({0.25f, 0.5f, 0.75f});
        scene.copyRenderItems(b, bv);
        check(b[0].color.r == 0.25f && b[1].worldTransform[3].x == 2.0f, "static color and latest live data publish together");
        rigid->setPosition({3, 0, 0});
        scene.copyRenderItems(a, av);
        check(a[0].worldTransform[3].x == 3.0f, "moved static packet published");
        rigid->setVisible(false);
        scene.copyRenderItems(a, av);
        check(!a[0].visible, "visibility toggle publishes");
        auto third = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
        world.addChild(std::move(third));
        scene.copyRenderItems(b, bv);
        check(b.size() == 3 && !b[0].visible, "appended slot resets the cached topology");
        rigid->setRoughnessOverride(0.35f);
        scene.copyRenderItems(a, av);
        check(a[0].roughnessOverride == 0.35f, "static roughness publishes without relying on a bounds change");
        live->setBodyMode(physics::BodyMode::Static);
        scene.copyRenderItems(a, av);
        check(a[1].stableSpatialBounds, "live-to-static cohort transition invalidates an existing slot");
        live->setBodyMode(physics::BodyMode::Dynamic);
        live->setPosition({4, 0, 0});
        scene.copyRenderItems(b, bv);
        check(!b[1].stableSpatialBounds && b[1].worldTransform[3].x == 4.0f,
              "static-to-live cohort transition restores dynamic updates");
        const auto removed = world.removeChild(*rigid);
        scene.copyRenderItems(a, av);
        check(removed && a.size() == 2 && a[0].worldTransform[3].x == 4.0f,
              "compacted slots preserve order and live movement after a static removal");
        rigid->setBodyMode(physics::BodyMode::Dynamic);
        check(!rigid->PhysicsChanged.hasListeners(), "detached part no longer retains render listener");
    }

    void testDrawPacketListenerLifetime() {
        World world;
        auto owner = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
        auto *part = owner.get();
        world.addChild(std::move(owner));
        {
            VisualScene scene{world};
            check(part->PhysicsChanged.hasListeners(), "tracked draw packet observes body mode");
        }
        part->setBodyMode(physics::BodyMode::Dynamic);
        check(!part->PhysicsChanged.hasListeners(), "destroyed scene no longer observes part");
    }

    void benchmarkIncrementalDrawPackets(int count) {
        World world;
        VisualScene scene{world};
        for (int i = 0; i < count; ++i) {
            auto node = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
            node->setBodyMode(physics::BodyMode::Static);
            node->setPosition({static_cast<float>(i), 0, 0});
            world.addChild(std::move(node));
        }
        auto mover = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
        auto *live = mover.get();
        live->setBodyMode(physics::BodyMode::Dynamic);
        world.addChild(std::move(mover));
        std::vector<render::RenderItem> packet;
        std::uint64_t revision = 0;
        scene.copyRenderItems(packet, revision);
        using Clock = std::chrono::steady_clock;
        const auto t0 = Clock::now();
        int samples = 0;
        do {
            live->setPosition({static_cast<float>(samples % 1024), 0, 1});
            scene.copyRenderItems(packet, revision);
            check(packet.back().worldTransform[3].z == 1.0f, "live transform reaches packet");
            ++samples;
        } while (Clock::now() - t0 < std::chrono::seconds{2});
        std::cout << "scene packet static=" << count << " live=1 cached=" << scene.usePersistentPackets()
                  << " batch_ms=" << std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / samples
                  << " samples=" << samples << '\n';
    }

    void testStains() {
        World world;
        VisualScene scene{world};
        auto owned = std::make_unique<MeshPartInstance>(render::MeshId{7}, "Plate");
        MeshPartInstance &plate = *owned;
        plate.setSize({2.0f, 4.0f, 2.0f});
        plate.setPosition({10.0f, 0.0f, 0.0f});
        world.addChild(std::move(owned));
        check(plate.stainResolution() == 256 && std::abs(plate.stainAbsorbency() - 0.15f) < 1e-6f,
              "a static part defaults to a 256 texel atlas and low absorbency");

        plate.stain({10.5f, 1.0f, 0.0f}, 0.1f, {0.3f, 0.01f, 0.02f}, 0.5f, 1.0f);
        std::vector<render::RenderItem> items{scene.renderItems().begin(), scene.renderItems().end()};
        std::vector<render::StainImpact> store;
        scene.takeStains(items, store);
        check(items.size() == 1 && items[0].stainSurface == plate.stainSurface() && items[0].stainImpacts.size() == 1,
              "the frame's item carries the queued impact");
        check(near(items[0].stainImpacts[0].localPoint, glm::vec3{0.25f, 0.25f, 0.0f}, 1.0e-5f),
              "the impact is in model space, before Size: " + str(items[0].stainImpacts[0].localPoint));
        check(near(glm::vec3{items[0].worldTransform * glm::vec4{items[0].stainImpacts[0].localPoint, 1.0f}},
                   glm::vec3{10.5f, 1.0f, 0.0f}, 1.0e-5f), "the item's transform takes it back to the World");
        std::vector<render::RenderItem> next{scene.renderItems().begin(), scene.renderItems().end()};
        scene.takeStains(next, store);
        check(next[0].stainImpacts.empty() && !next[0].stainClear, "an impact reaches one frame only");

        plate.setVisible(false);
        plate.stain({10.0f, 0.0f, 0.0f}, 0.1f, {0.3f, 0.01f, 0.02f});
        std::vector<render::RenderItem> hidden{scene.renderItems().begin(), scene.renderItems().end()};
        scene.takeStains(hidden, store);
        check(hidden[0].stainImpacts.empty() && plate.pendingStains().size() == 1, "a hidden part keeps its stains queued");
        plate.setVisible(true);
        plate.clearStains();
        std::vector<render::RenderItem> cleared{scene.renderItems().begin(), scene.renderItems().end()};
        scene.takeStains(cleared, store);
        check(cleared[0].stainClear && cleared[0].stainImpacts.empty(), "a clear reaches the frame and drops the queue");

        plate.setStainAbsorbency(0.9f);
        check(scene.renderItems()[0].stainAbsorbency == 0.9f, "StainAbsorbency reaches the cached item");
        const auto *property = reflection::Registry::instance().property(plate, "StainResolution");
        check(property != nullptr && !property->readOnly() && property->authored && !property->authored(plate),
              "StainResolution is a property, left out of scenes until set");

        LuauRuntime runtime{world, std::chrono::milliseconds{500}};
        const std::string script = runtime.execute(R"(
            local plate = game.World:FindFirstChild("Plate")
            assert(plate.StainResolution == 256)
            plate.StainResolution = 128
            assert(plate.StainResolution == 128)
            assert(not pcall(function() plate.StainResolution = 3 end))
            plate:Stain(Vector3.new(10, 0, 0), 0.05, Color3.new(1, 0, 0))
            plate:Stain(Vector3.new(10, 0, 0), 0.05, Color3.new(0.5, 0.5, 0.5), 0.25, 0)
            assert(not pcall(function() plate:Stain(Vector3.new(10, 0, 0), -1, Color3.new(1, 0, 0)) end))
            assert(not pcall(function() plate:Stain(Vector3.new(10, 0, 0), 0.05, Color3.new(1, 0, 0), 2) end))
            plate:ClearStains()
            plate:Stain(Vector3.new(10, 0, 0), 0.05, Color3.new(0.5, 0.5, 0.5), 0.25, 0)
        )", "stain.luau");
        check(script.empty(), "Luau stains: " + script);
        check(plate.stainResolution() == 128 && plate.stainClearPending() && plate.pendingStains().size() == 1,
              "Luau queues a clear and the stain after it");
        const render::StainImpact &grey = plate.pendingStains()[0];
        check(std::abs(grey.color.r - std::pow(0.5f, 2.2f)) < 1e-4f && grey.amount == 0.25f && grey.wetness == 0.0f,
              "a Luau Color3 is laid down as linear albedo");
    }

    void testHandCurl() {
        types::SkinData skin;
        skin.name = "Hand";
        skin.joints = {{.name = "Hand"}};
        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(skin);
        source->vertices = {
            types::Vertex{{0, 0.13f, 0}, {0, 0, 1}, {0, 0}, {1, 0, 0, 1}},
            types::Vertex{{0, 0.01f, 0}, {0, 0, 1}, {0, 0}, {1, 0, 0, 1}},
        };
        source->influences = {
            {.joints = {0, 0, 0, 0}, .weights = {1, 0, 0, 0}},
            {.joints = {0, 0, 0, 0}, .weights = {1, 0, 0, 0}},
        };
        MeshPartInstance mesh{render::MeshId{1}, "Hand"};
        mesh.setSkin(source);
        mesh.setHandCurl("Hand", 1.0f);
        mesh.updateSkinning();
        check(!near(mesh.visualTransform().deformedVertices[0].position, source->vertices[0].position),
              "curl moves the fingers");
        check(near(mesh.visualTransform().deformedVertices[1].position, source->vertices[1].position),
              "curl leaves the wrist fixed");
        mesh.setHandCurl("Hand", 0.0f);
        mesh.updateSkinning();
        check(near(mesh.visualTransform().deformedVertices[0].position, source->vertices[0].position),
              "opening the hand restores its shape");
        mesh.setHandCurl("Hand", 1.0f, -1.0f);
        mesh.updateSkinning();
        check(mesh.visualTransform().deformedVertices[0].position.x < 0,
              "mirrored hand curls in the opposite direction");
    }

    void testCloth() {
        types::SkinData skin;
        skin.name = "Cloth";
        skin.joints = {{.name = "Root"}};
        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(skin);
        // A 5x5 sheet, 10 cm apart, in the XY plane facing +Z: the top row
        // pinned, the rest free to 5 cm. Behind it, 3 mm in, its inner shell.
        constexpr int side = 5;
        for (int shell = 0; shell < 2; ++shell)
            for (int row = 0; row < side; ++row)
                for (int column = 0; column < side; ++column) {
                    types::Vertex v{{column * 0.1f, 2.0f - row * 0.1f, shell == 0 ? 0.0f : -0.003f},
                                    {0, 0, shell == 0 ? 1.0f : -1.0f}, {0, 0}, {1, 0, 0, 1}};
                    v.uv1 = {row == 0 ? 0.0f : 0.05f, shell == 0 ? 1.0f : 0.0f};
                    source->vertices.push_back(v);
                }
        source->influences.assign(source->vertices.size(), {.joints = {0, 0, 0, 0}, .weights = {1, 0, 0, 0}});
        for (int shell = 0; shell < 2; ++shell)
            for (int row = 0; row + 1 < side; ++row)
                for (int column = 0; column + 1 < side; ++column) {
                    const uint32_t a = shell * side * side + row * side + column, b = a + 1, c = a + side, d = c + 1;
                    source->indices.insert(source->indices.end(), {a, c, b, b, c, d});
                }
        MeshPartInstance mesh{render::MeshId{1}, "Sheet"};
        mesh.setSkin(source);
        check(mesh.enableCloth(), "a mesh with authored max distances becomes cloth");
        check(mesh.clothParticleCount() == side * side, "one particle per outer vertex: " +
              std::to_string(mesh.clothParticleCount()));
        const auto deformed = [&] { return mesh.visualTransform().deformedVertices; };
        const auto stepFor = [&](const float seconds) {
            for (float t = 0.0f; t < seconds; t += 1.0f / 60.0f) mesh.stepCloth(1.0f / 60.0f);
        };
        mesh.stepCloth(1.0f / 60.0f); // primes on the skinned pose
        stepFor(1.0f);
        {
            const auto v = deformed();
            bool pinned = true, within = true, shell = true;
            for (int i = 0; i < side * side; ++i) {
                const float moved = glm::length(v[i].position - source->vertices[i].position);
                if (i < side) pinned = pinned && moved < 1.0e-5f;
                else within = within && moved <= 0.0501f;
                const glm::vec3 inner = v[i + side * side].position - source->vertices[i + side * side].position;
                shell = shell && near(inner, v[i].position - source->vertices[i].position, 1.0e-5f);
            }
            check(pinned, "pinned cloth moves only with its bones");
            check(within, "free cloth stays within its max distance");
            check(shell, "the inner shell follows the outer surface");
            check(mesh.clothMotion().x < 0.001f, "upright, as authored, the cloth keeps its drape: " +
                  std::to_string(mesh.clothMotion().x));
        }
        // Face down, held along one edge: the loose side droops away from
        // the body (outward, model +Z).
        mesh.setLocalPFrame(PFrame{{0, 0, 0}, glm::angleAxis(glm::half_pi<float>(), glm::vec3{1, 0, 0})});
        stepFor(1.0f);
        {
            const auto v = deformed();
            float droop = 0.0f;
            for (int i = 3 * side; i < side * side; ++i)
                droop = std::max(droop, v[i].position.z - source->vertices[i].position.z);
            check(droop > 0.01f && droop <= 0.0501f, "free cloth hangs under gravity: " + std::to_string(droop));
        }
        // Lay the sheet flat, face up: gravity now pushes it into the body.
        mesh.setLocalPFrame(PFrame{{0, 0, 0}, glm::angleAxis(-glm::half_pi<float>(), glm::vec3{1, 0, 0})});
        stepFor(1.0f);
        {
            const auto v = deformed();
            bool outside = true;
            for (int i = 0; i < side * side; ++i)
                outside = outside && v[i].position.z - source->vertices[i].position.z >= -0.0041f;
            check(outside, "cloth never sinks into its skinned surface");
        }
        // Moving the body swings the cloth behind it, then it settles back.
        mesh.setLocalPFrame(PFrame{});
        mesh.resetCloth();
        mesh.stepCloth(1.0f / 60.0f);
        for (int frame = 1; frame <= 6; ++frame)
            mesh.setLocalPFrame(PFrame{{frame * 0.05f, 0, 0}, glm::quat{1, 0, 0, 0}}), mesh.stepCloth(1.0f / 60.0f);
        check(deformed()[side * side - 1].position.x < source->vertices[side * side - 1].position.x - 0.005f,
              "moving the body leaves the loose cloth trailing");
        mesh.setLocalPFrame(PFrame{{20.0f, 0, 0}, glm::quat{1, 0, 0, 0}});
        mesh.stepCloth(1.0f / 60.0f);
        check(near(deformed()[side * side - 1].position, source->vertices[side * side - 1].position, 1.0e-5f),
              "a teleport snaps the cloth onto the pose");
        // Worn on a body that stands where its loose rows hang, it is pushed out
        // in front of it; the pinned row stays, and a pause changes nothing.
        mesh.setLocalPFrame(PFrame{});
        {
            auto block = std::make_shared<SkinnedMeshSource>();
            // On a bone of its own: cloth may lie as deep as it was made in the bone that holds it.
            types::SkinData frame;
            frame.name = "Block";
            frame.joints = {{.name = "Root"}, {.name = "Chest"}};
            block->skeleton = std::make_shared<const Skeleton>(frame);
            for (const float x : {-0.2f, 0.6f})
                for (const float y : {1.5f, 1.85f})
                    for (const float z : {-0.15f, 0.03f}) block->vertices.push_back({{x, y, z}, {0, 0, 1}, {0, 0}, {1, 0, 0, 1}});
            block->influences.assign(8, {.joints = {1, 0, 0, 0}, .weights = {1, 0, 0, 0}});
            block->indices = {0, 1, 2, 1, 3, 2, 4, 6, 5, 5, 6, 7};
            MeshPartInstance body{render::MeshId{2}, "Block"};
            body.setSkin(block);
            mesh.wearOn(&body);
            mesh.setClothSettings({.backstop = 0.0f, .bodyMargin = 0.005f});
            mesh.resetCloth();
            const auto outside = [&] {
                const auto v = deformed();
                bool out = true;
                for (int i = 2 * side; i < side * side; ++i) out = out && v[i].position.z >= 0.0345f;
                return out;
            };
            for (int i = 0; i < 30; ++i) mesh.prepareCloth(), mesh.stepCloth(1.0f / 60.0f);
            check(outside(), "free cloth is pushed out of the body it is worn on");
            check(near(deformed()[2].position, source->vertices[2].position, 1.0e-5f), "a body does not move pinned cloth");
            mesh.prepareCloth();
            mesh.stepCloth(0.0f);
            check(outside(), "a step of no time leaves cloth outside the body");
            // The body's mesh changes under it, to one with fewer joints: it meets that one.
            auto lean = std::make_shared<SkinnedMeshSource>(*block);
            lean->skeleton = source->skeleton;
            lean->influences.assign(8, {.joints = {0, 0, 0, 0}, .weights = {1, 0, 0, 0}});
            body.setSkin(lean);
            mesh.prepareCloth();
            mesh.stepCloth(1.0f / 60.0f);
            check(mesh.clothEnabled(), "cloth outlives a change of the body it is worn on");
            // Paused while pressed against it, it does not gather speed.
            body.setSkin(block);
            for (int i = 0; i < 30; ++i) mesh.prepareCloth(), mesh.stepCloth(1.0f / 60.0f);
            const auto before = deformed()[side * side - 1].position;
            for (int i = 0; i < 60; ++i) mesh.prepareCloth(), mesh.stepCloth(0.0f);
            mesh.prepareCloth();
            mesh.stepCloth(1.0f / 60.0f);
            check(glm::distance(before, deformed()[side * side - 1].position) < 0.01f, "a pause leaves cloth at rest");
            mesh.wearOn(nullptr);
            mesh.prepareCloth();
        }
        // Hair on a head laid flat falls as far as its strands are long, and no
        // further than the ground.
        {
            mesh.setClothSettings({.maxDistanceScale = 10.0f, .shape = 0.02f, .stretch = 0.9f, .iterations = 4, .backstop = 0.0f, .strands = true});
            const PFrame flat{{0, 0, 0}, glm::angleAxis(glm::radians(-90.0f), glm::vec3{1, 0, 0})};
            mesh.setLocalPFrame(flat);
            mesh.resetCloth();
            const auto lie = [&](const float seconds, const float slack, float &lowest) {
                stepFor(seconds);
                const auto v = deformed();
                const float held = flat.transformPoint(v[2].position).y;
                lowest = 0.0f;
                bool whole = true;
                for (int i = 0; i < side * side; ++i) {
                    lowest = std::min(lowest, flat.transformPoint(v[i].position).y - held);
                    whole = whole && glm::distance(v[i].position, v[i % side].position) <= static_cast<float>(i / side) * 0.1f + slack;
                }
                return whole;
            };
            float lowest = 0.0f;
            check(lie(3.0f, 0.15f, lowest), "a strand is never longer than it was made");
            check(lowest < -0.25f, "hair falls when the head lies down: " + std::to_string(lowest));
            const float held = flat.transformPoint(source->vertices[2].position).y;
            mesh.setClothFloor({0, held - 0.12f, 0}, {0, 1, 0});
            stepFor(1.0f);
            check(lie(1.0f, 0.15f, lowest) && lowest > -0.1205f && lowest < -0.1f, "it comes to rest on the ground: " + std::to_string(lowest));
            mesh.clearClothFloor();
            mesh.setLocalPFrame(PFrame{});
            mesh.resetCloth();
        }
        bool rejected = false;
        try { mesh.setClothSettings({.damping = 2.0f}); } catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "invalid cloth settings are rejected");
        mesh.disableCloth();
        mesh.updateSkinning();
        check(!mesh.clothEnabled() && near(deformed()[side * side - 1].position, source->vertices[side * side - 1].position, 1.0e-5f),
              "disabling cloth restores the skinned pose");
        auto plain = std::make_shared<SkinnedMeshSource>(*source);
        for (auto &v : plain->vertices) v.uv1 = {0, 0};
        MeshPartInstance body{render::MeshId{2}, "Plain"};
        body.setSkin(plain);
        check(!body.enableCloth() && !body.clothEnabled(), "a mesh without max distances is not cloth");
    }

    // Two quads folded along a UV seam: the seam's vertices are split in two.
    std::shared_ptr<SkinnedMeshSource> morphSheet() {
        types::SkinData skin;
        skin.joints.push_back({.name = "Root"});
        auto source = std::make_shared<SkinnedMeshSource>();
        source->skeleton = std::make_shared<const Skeleton>(skin);
        const glm::vec4 tangent{1, 0, 0, 1};
        for (const glm::vec3 p : {glm::vec3{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, // left quad
                                  {1, 0, 0}, {2, 0, 0}, {2, 1, 0}, {1, 1, 0}})         // right quad
            source->vertices.emplace_back(p, glm::vec3{0, 0, 1}, glm::vec2{0}, tangent);
        source->influences.assign(8, {.joints = {0, 0, 0, 0}, .weights = {1, 0, 0, 0}});
        source->indices = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
        source->morphs = std::make_shared<const std::vector<types::MorphTargetData>>(std::vector<types::MorphTargetData>{
            {"ridge", {1, 2, 4, 7}, std::vector<glm::vec3>(4, {0, 0, 0.5f})},
            {"tall", {2, 3, 6, 7}, std::vector<glm::vec3>(4, {0, 1, 0})}});
        return source;
    }

    void testMorphs() {
        const auto source = morphSheet();
        MeshPartInstance mesh{render::MeshId{1}, "Face"}, other{render::MeshId{1}, "Other"};
        mesh.setSkin(source);
        other.setSkin(source);
        JointTransform moved = mesh.jointLocal(0);
        moved.translation = {5, 0, 0};
        mesh.setJointLocal(0, moved);
        const std::vector<std::pair<std::string, float>> weights{{"ridge", 0.5f}, {"tall", 1.0f}, {"no such morph", 1.0f}};
        mesh.setMorphs(weights);
        const auto shape = [](MeshPartInstance &part) { part.updateSkinning(); return part.visualTransform().deformedVertices; };
        check(near(shape(mesh)[2].position, {6, 2, 0.25f}), "morphs add up, under the pose the part had: " + str(shape(mesh)[2].position));
        check(near(shape(other)[2].position, {1, 1, 0}) && near(source->vertices[2].position, {1, 1, 0}),
              "another part with the same mesh keeps its shape");
        const glm::vec3 left = shape(mesh)[1].normal, right = shape(mesh)[4].normal;
        check(near(left, right, 1.0e-5f), "a UV seam stays smooth: " + str(left) + " " + str(right));
        check(shape(mesh)[0].normal.x < -0.1f && shape(mesh)[5].normal.x > 0.1f, "normals turn with the surface");
        const glm::vec4 tangent = shape(mesh)[0].tangent;
        check(std::abs(glm::dot(glm::vec3{tangent}, shape(mesh)[0].normal)) < 1.0e-4f && tangent.w == 1.0f, "tangents stay square to them");
        check(mesh.boneHullPoints(0).size() >= 4 && std::ranges::any_of(mesh.boneHullPoints(0), [](const glm::vec3 p) { return p.y > 1.9f; }),
              "colliders are built from the new shape");
        mesh.setMorphs(std::vector<std::pair<std::string, float>>{{"tall", 1.0f}});
        check(near(shape(mesh)[2].position, {6, 2, 0}), "weights replace the last ones, never pile up");
        mesh.setMorphs({});
        check(near(shape(mesh)[2].position, {6, 1, 0}) && mesh.skin() == source, "no weights restore the mesh");
        bool refused = false;
        try { mesh.setMorphs(std::vector<std::pair<std::string, float>>{{"tall", std::nanf("")}}); }
        catch (const std::invalid_argument &) { refused = true; }
        check(refused && near(shape(mesh)[2].position, {6, 1, 0}), "a weight that is not a number is refused");

        // Worn on a body, a part takes its pose, whichever of the two goes first.
        {
            auto body = std::make_unique<MeshPartInstance>(render::MeshId{1}, "Body");
            body->setSkin(source);
            MeshPartInstance shirt{render::MeshId{2}, "Shirt"};
            shirt.setSkin(morphSheet());
            shirt.wearOn(body.get());
            body->setJointLocal(0, moved);
            shirt.adoptPose();
            check(near(shape(shirt)[0].position, {5, 0, 0}), "a garment takes its body's pose");
            shirt.setMorphs(weights);
            shirt.adoptPose();
            check(near(shape(shirt)[2].position, {6, 2, 0.25f}), "and keeps to it when reshaped");
            { MeshPartInstance hat{render::MeshId{3}, "Hat"}; hat.setSkin(source); hat.wearOn(body.get()); }
            bool looped = false;
            try { body->wearOn(&shirt); } catch (const std::invalid_argument &) { looped = true; }
            check(looped, "two parts cannot wear each other");
            body.reset();
            shirt.adoptPose();
            check(shirt.wornOn() == nullptr && near(shape(shirt)[0].position, {5, 0, 0}), "a garment outlives its body");
        }

        types::VisualAssetBundle bundle;
        bundle.meshes.emplace_back();
        bundle.meshes[0].vertices = source->vertices;
        bundle.meshes[0].morphs = *source->morphs;
        const auto back = pack::readBundle(pack::cookBundle(bundle));
        check(back.meshes[0].morphs.size() == 2 && back.meshes[0].morphs[1].name == "tall" &&
              back.meshes[0].morphs[1].vertices == bundle.meshes[0].morphs[1].vertices &&
              back.meshes[0].morphs[1].offsets == bundle.meshes[0].morphs[1].offsets, "morphs survive packing");
    }

    void testCookRoundTrip(const types::VisualAssetBundle &bundle) {
        types::VisualAssetBundle sample;
        sample.meshes.emplace_back();
        const auto emptySize = pack::cookBundle(sample).size();
        sample.meshes[0].vertices.emplace_back(glm::vec3{1, 2, 3}, glm::vec3{0, 1, 0}, glm::vec2{0}, glm::vec4{1, 0, 0, 1});
        sample.meshes[0].vertices[0].color = glm::vec4{0.1f};
        const auto bytes = pack::cookBundle(sample);
        check(bytes.size() - emptySize == 56, "cooked vertices keep the original 56-byte layout");
        const auto cookedVertex = pack::readBundle(bytes).meshes[0].vertices[0];
        check(near(cookedVertex.position, {1, 2, 3}) && near(glm::vec3{cookedVertex.color}, glm::vec3{1}),
              "cooked vertices reload without per-instance paint");
        const types::VisualAssetBundle back = pack::readBundle(pack::cookBundle(bundle));
        check(back.skins.size() == bundle.skins.size() && back.animations.size() == bundle.animations.size(),
              "cooked bundle keeps skins and clips");
        check(back.meshes[0].skin.size() == bundle.meshes[0].skin.size(), "cooked bundle keeps influences");
        check(back.objects[0].skinIndex == bundle.objects[0].skinIndex, "cooked bundle keeps skin references");
        const auto &a = bundle.skins[0].joints[1];
        const auto &b = back.skins[0].joints[1];
        check(a.name == b.name && a.parent == b.parent && a.inverseBind == b.inverseBind, "joints round trip");
        const auto &ca = bundle.animations[0].channels[0];
        const auto &cb = back.animations[0].channels[0];
        check(ca.target == cb.target && ca.times == cb.times && ca.values == cb.values, "channels round trip");
        check(back.animations[0].rest.size() == bundle.animations[0].rest.size(), "rest poses round trip");
    }

    void testAnimationDocument() {
        types::AnimationClipData original;
        original.name = "Wave \"hello\"";
        original.duration = 2.0f;
        original.channels.push_back(channel("Hips", types::AnimationProperty::Translation, {0, 1},
                                            {{0, 0, 0, 0}, {0, 1.5f, 0, 0}}));
        original.channels.push_back(channel("Hips", types::AnimationProperty::Rotation, {0, 2},
                                            {{0, 0, 0, 1},
                                             xyzw(glm::angleAxis(0.5f, glm::vec3{0, 1, 0}))}));
        types::AnimationRestData rest;
        rest.target = "Hips";
        rest.translation = {0, 1, 0};
        rest.rotation = glm::angleAxis(0.25f, glm::vec3{1, 0, 0});
        rest.scale = {1, 2, 1};
        rest.parentRotation = glm::angleAxis(0.1f, glm::vec3{0, 0, 1});
        original.rest.push_back(rest);

        const std::string encoded = serializeAnimationDocument(original);
        const types::AnimationClipData decoded = parseAnimationDocument(encoded);
        check(decoded.name == original.name, "authored clip name round trips");
        check(near(decoded.duration, original.duration), "authored clip duration round trips");
        check(decoded.channels.size() == 2 && decoded.rest.size() == 1,
              "authored clip channels and rest round trip");
        check(decoded.channels[0].target == "Hips" &&
              decoded.channels[0].property == types::AnimationProperty::Translation &&
              decoded.channels[0].times == original.channels[0].times &&
              decoded.channels[0].values == original.channels[0].values,
              "authored translation keys round trip");
        check(decoded.channels[1].property == types::AnimationProperty::Rotation &&
              decoded.channels[1].values.size() == 2,
              "authored rotation keys round trip");
        check(decoded.rest[0].target == "Hips" && near(decoded.rest[0].translation, {0, 1, 0}) &&
              near(decoded.rest[0].scale, {1, 2, 1}),
              "authored rest pose round trips");
        check(isAnimationDocumentPath("assets/animations/Wave.YORKANIM"),
              "the authored clip extension is case-insensitive");

        bool rejected = false;
        try {
            (void)parseAnimationDocument(R"({"schemaVersion":1,"name":"Bad","duration":1,"channels":[{"target":"Hips","property":"rotation","interpolation":"linear","times":[0,1],"values":[[0,0,0,1]]}],"rest":[]})");
        } catch (const std::exception &) {
            rejected = true;
        }
        check(rejected, "mismatched authored keys are rejected");
    }

    void testReflection() {
        const auto animator = reflection::Registry::instance().create("Animator");
        check(dynamic_cast<AnimatorInstance *>(animator.get()) != nullptr, "Animator is creatable by class name");
        const auto *property = reflection::Registry::instance().property(*animator, "ClipRotation");
        check(property != nullptr && !property->readOnly(), "ClipRotation is an authored property");
    }

    void testLuau() {
        World world;
        AnimationSystem system{world};
        LuauRuntime runtime{world, std::chrono::milliseconds{500}};
        const auto walk = holdClip("Walk", "A", types::AnimationProperty::Translation, {3, 0, 0, 0});
        runtime.setAnimationClips([&](std::string_view key) -> std::shared_ptr<const AnimationClip> {
            return key == "anim#Walk" ? walk : nullptr;
        });
        const std::string setup = runtime.execute(R"(
            local rig = Instance.new("Instance")
            rig.Name = "Rig"
            rig.Parent = game.World
            local a = Instance.new("Part")
            a.Name = "A"
            a.Parent = rig
            local animator = Instance.new("Animator")
            animator.Parent = rig
            assert(not pcall(function() animator:LoadAnimation("missing") end))
            local track = animator:LoadAnimation("anim#Walk")
            assert(track.Name == "Walk" and track.Length == 1)
            assert(track.Priority == Enum.AnimationPriority.Core)
            track.Priority = Enum.AnimationPriority.Action
            assert(track.Priority == Enum.AnimationPriority.Action)
            assert(not pcall(function() track.Priority = "Action" end))
            track.Looped = true
            local loops = 0
            track.DidLoop:Connect(function()
                loops += 1
                rig.Name = "Looped" .. loops
            end)
            track:Play(0)
            assert(track.IsPlaying and track.WeightCurrent == 1)
            assert(#animator:GetPlayingAnimationTracks() == 1)
            assert(animator:GetPlayingAnimationTracks()[1] == track)
        )", "animation_setup.luau");
        check(setup.empty(), "Luau setup: " + setup);
        system.update(1.25f);
        for (const auto &diagnostic : runtime.takeDiagnostics())
            check(false, "Luau callback: " + diagnostic);
        const std::string after = runtime.execute(R"(
            local rig = game.World:FindFirstChild("Looped1")
            assert(rig, "DidLoop ran once")
            assert(rig:FindFirstChild("A").Position.X == 3)
            local animator = rig:FindFirstChild("Animator")
            local track = animator:GetPlayingAnimationTracks()[1]
            assert(math.abs(track.TimePosition - 0.25) < 1e-4)
            assert(animator:GetJointPFrame("A").Position.X == 3)
            track:AdjustSpeed(2)
            assert(track.Speed == 2)
            track:Stop(0)
            assert(not track.IsPlaying)
        )", "animation_after.luau");
        check(after.empty(), "Luau after update: " + after);
        system.update(0.1f);
        const std::string released = runtime.execute(R"(
            local rig = game.World:FindFirstChild("Looped1")
            assert(rig:FindFirstChild("A").Position.X == 0)
            assert(rig:FindFirstChild("Animator"):GetJointPFrame("A") == nil)
        )", "animation_released.luau");
        check(released.empty(), "Luau after release: " + released);
    }
}

namespace {
    // Two ranges: "ahead" (trajectory straight forward, the leg swings about
    // X) and "left" (trajectory to +X, the leg swings about Z). Features are
    // only the one-point trajectory, so a search picks the range whose
    // trajectory matches.
    MotionDatabase::Data syntheticMotion() {
        MotionDatabase::Data data;
        data.frameTime = 1.0f / 60.0f;
        data.joints = {"hips", "leg"};
        data.ranges = {{0, 120, "loco/ahead"}, {120, 240, "loco/left"}};
        data.featureCount = 4;
        data.trajectoryOffset = 0;
        data.trajectoryPoints = 1;
        data.trajectoryTimes = {0.5f};
        for (uint32_t frame = 0; frame < 240; ++frame) {
            const bool left = frame >= 120;
            const float phase = static_cast<float>(frame % 120) * 0.05f;
            data.hips.emplace_back(0.0f, 1.0f + 0.02f * std::sin(phase), 0.0f);
            data.rotations.emplace_back(1.0f, 0.0f, 0.0f, 0.0f);
            data.rotations.push_back(glm::angleAxis(0.4f * std::sin(phase),
                                                    left ? glm::vec3{0, 0, 1} : glm::vec3{1, 0, 0}));
            data.rootVelocity.emplace_back(left ? 1.0f : 0.0f, 0.0f, left ? 0.0f : 1.0f);
            data.rootYawRate.push_back(0.0f);
            data.contacts.push_back(static_cast<uint8_t>(frame % 2 ? 1 : 2));
            const glm::vec2 direction = left ? glm::vec2{1, 0} : glm::vec2{0, 1};
            data.features.insert(data.features.end(), {direction.x, direction.y, direction.x, direction.y});
        }
        data.featureOffset = {0, 0, 0, 0};
        data.featureScale = {1, 1, 1, 1};
        return data;
    }

    // The .yorkmotion layout MotionDatabase::parse reads (see its header).
    std::string encodeMotion(const MotionDatabase::Data &data) {
        std::string out = "YMOTION1";
        const auto put = [&out](const auto value) {
            out.append(reinterpret_cast<const char *>(&value), sizeof(value));
        };
        const auto putString = [&](const std::string &value) {
            put(static_cast<uint16_t>(value.size()));
            out += value;
        };
        put(uint32_t{1});
        put(static_cast<uint32_t>(data.joints.size()));
        put(static_cast<uint32_t>(data.hips.size()));
        put(static_cast<uint32_t>(data.ranges.size()));
        put(data.featureCount);
        put(data.trajectoryOffset);
        put(data.trajectoryPoints);
        put(data.frameTime);
        for (const auto &joint : data.joints) putString(joint);
        for (const auto &range : data.ranges) {
            put(range.begin);
            put(range.end);
            putString(range.name);
        }
        for (const float time : data.trajectoryTimes) put(time);
        for (std::size_t frame = 0; frame < data.hips.size(); ++frame) {
            for (int axis = 0; axis < 3; ++axis) put(data.hips[frame][axis]);
            for (std::size_t joint = 0; joint < data.joints.size(); ++joint) {
                const glm::quat &q = data.rotations[frame * data.joints.size() + joint];
                put(q.x); put(q.y); put(q.z); put(q.w);
            }
            for (int axis = 0; axis < 3; ++axis) put(data.rootVelocity[frame][axis]);
            put(data.rootYawRate[frame]);
            put(data.contacts[frame]);
        }
        for (const float value : data.features) put(value);
        for (const float value : data.featureOffset) put(value);
        for (const float value : data.featureScale) put(value);
        return out;
    }

    float angleBetween(const glm::quat &a, const glm::quat &b) {
        return 2.0f * std::acos(std::min(1.0f, std::abs(glm::dot(a, b))));
    }

    void testMotionDatabase() {
        const MotionDatabase::Data data = syntheticMotion();
        const std::string bytes = encodeMotion(data);
        const MotionDatabase db = MotionDatabase::parse(bytes);
        check(db.frameCount() == 240 && db.jointCount() == 2 && db.featureCount() == 4, "motion db sizes");
        check(db.ranges().size() == 2 && db.ranges()[1].name == "loco/left", "motion db ranges");
        check(near(db.hipsTranslation(7), data.hips[7]), "motion db hips");
        check(near(db.rotation(130, 1), data.rotations[130 * 2 + 1]), "motion db rotation");
        check(db.contacts(3) == 1 && near(db.rootVelocity(200), glm::vec3{1, 0, 0}), "motion db root data");
        check(db.rangeOf(119)->name == "loco/ahead" && db.rangeOf(120)->name == "loco/left" && db.rangeOf(240) == nullptr,
              "motion db rangeOf");

        bool threw = false;
        try { (void)MotionDatabase::parse(bytes.substr(0, bytes.size() - 3)); } catch (const std::runtime_error &) { threw = true; }
        check(threw, "truncated motion db is rejected");
        threw = false;
        try { (void)MotionDatabase::parse(bytes + "x"); } catch (const std::runtime_error &) { threw = true; }
        check(threw, "trailing bytes are rejected");
        threw = false;
        try { (void)MotionDatabase::parse("NOTMOTION"); } catch (const std::runtime_error &) { threw = true; }
        check(threw, "bad magic is rejected");

        // Editing support: the serializer is the inverse of parse, and data
        // extracted for editing keeps every field.
        const MotionDatabase::Data extracted = db.toData();
        check(extracted.joints == data.joints && extracted.ranges.size() == data.ranges.size() &&
              extracted.frameTime == data.frameTime && extracted.featureCount == data.featureCount &&
              extracted.features == data.features,
              "motion database toData keeps joints, ranges, timing and features");
        const std::string serialized = serializeMotionDatabase(extracted);
        check(serialized.size() == bytes.size(), "motion database serialization keeps the file size");
        const MotionDatabase reloaded = MotionDatabase::parse(serialized);
        check(reloaded.frameCount() == db.frameCount() && reloaded.jointCount() == db.jointCount() &&
              reloaded.ranges().size() == db.ranges().size() &&
              near(reloaded.features(230)[3], db.features(230)[3]),
              "serialized motion edits parse back");
        bool samePose = true;
        for (std::size_t joint = 0; joint < db.jointCount(); ++joint)
            samePose = samePose && near(reloaded.rotation(130, static_cast<uint32_t>(joint)),
                                        db.rotation(130, static_cast<uint32_t>(joint)));
        check(samePose && near(reloaded.hipsTranslation(130), db.hipsTranslation(130)),
              "serialized motion edits keep the poses");
    }

    void testMotionImport() {
        // A tiny humanoid the clip and the database share.
        types::SkinData skin;
        skin.name = "ImportRig";
        skin.joints = {
            {.name = "hips", .translation = {0.0f, 1.0f, 0.0f}},
            {.name = "thigh.L", .parent = 0u, .translation = {0.1f, -0.4f, 0.0f}},
            {.name = "foot.L", .parent = 1u, .translation = {0.0f, -0.4f, 0.0f}},
            {.name = "thigh.R", .parent = 0u, .translation = {-0.1f, -0.4f, 0.0f}},
            {.name = "foot.R", .parent = 3u, .translation = {0.0f, -0.4f, 0.0f}},
        };
        const Skeleton skeleton{skin};

        MotionDatabase::Data base;
        base.frameTime = 1.0f / 60.0f;
        base.joints = {"hips", "thigh.L", "foot.L", "thigh.R", "foot.R"};
        base.ranges = {{0, 2, "Base"}};
        base.featureCount = 27;
        base.trajectoryOffset = 15;
        base.trajectoryPoints = 3;
        base.trajectoryTimes = {1.0f / 60.0f * 20.0f, 1.0f / 60.0f * 40.0f, 1.0f / 60.0f * 60.0f};
        for (int frame = 0; frame < 2; ++frame) {
            base.hips.emplace_back(0.0f, 1.0f, 0.0f);
            for (int joint = 0; joint < 5; ++joint)
                base.rotations.emplace_back(1.0f, 0.0f, 0.0f, 0.0f);
            base.rootVelocity.emplace_back(0.0f);
            base.rootYawRate.push_back(0.0f);
            base.contacts.push_back(0);
        }
        base.features.assign(2 * 27, 0.0f);
        base.featureOffset.assign(27, 0.0f);
        base.featureScale.assign(27, 1.0f);

        types::AnimationClipData clip;
        clip.name = "Walk Import";
        clip.duration = 1.0f;
        clip.channels.push_back(channel("hips", types::AnimationProperty::Translation, {0.0f, 1.0f},
                                        {{0.0f, 1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 1.0f, 0.0f}}));
        clip.channels.push_back(channel("thigh.L", types::AnimationProperty::Rotation, {0.0f, 1.0f},
                                        {{0.0f, 0.0f, 0.0f, 1.0f},
                                         xyzw(glm::angleAxis(0.5f, glm::vec3{1, 0, 0}))}));
        const MotionDatabase::Data imported = importAnimationIntoMotionDatabase(base, clip, skeleton, "Walk");
        check(imported.hips.size() == 62 && imported.rotations.size() == 62 * 5,
              "import appends 60 resampled frames");
        check(imported.ranges.size() == 2 && imported.ranges.back().name == "Walk" &&
              imported.ranges.back().begin == 2 && imported.ranges.back().end == 62,
              "import appends one range after the existing frames");
        check(imported.features.size() == 62 * 27 && imported.featureOffset.size() == 27 &&
              imported.featureScale.size() == 27,
              "import renormalizes features for every frame");
        check(near(imported.hips.front().y, 1.0f), "import keeps the hips height");
        check(glm::length(imported.rootVelocity.back()) > 0.1f, "import computes root velocity");
        check(imported.featureScale != base.featureScale, "import recomputes feature scales");
        bool positive = true;
        for (const float scale : imported.featureScale)
            positive = positive && scale > 0.0f;
        check(positive, "import keeps every feature scale positive");
        const MotionDatabase reloaded = MotionDatabase::parse(serializeMotionDatabase(imported));
        check(reloaded.ranges().size() == 2 && reloaded.frameCount() == 62,
              "imported motion database round trips through the file format");
    }

    void testMotionMatcher() {
        auto db = std::make_shared<const MotionDatabase>(syntheticMotion());
        MotionMatcher matcher{db};
        const glm::vec3 ahead{0, 0, 1}, left{1, 0, 0};
        std::array<glm::vec3, 1> position{glm::vec3{0, 0, 0.5f}}, direction{ahead};
        matcher.setTrajectory(position, direction);
        const float dt = 1.0f / 60.0f;
        matcher.update(dt);
        check(matcher.rangeName() == "loco/ahead", "first search picks the matching range");

        // Ask for the other trajectory: within one search interval the
        // matcher jumps, and the frame of the jump shows no pop.
        direction[0] = left;
        position[0] = glm::vec3{0.5f, 0, 0};
        matcher.setTrajectory(position, direction);
        glm::quat before = matcher.pose()[1].rotation;
        float worstStep = 0.0f;
        bool jumped = false;
        for (int i = 0; i < 30; ++i) {
            const uint64_t transitions = matcher.transitions();
            matcher.update(dt);
            const float step = angleBetween(before, matcher.pose()[1].rotation);
            worstStep = std::max(worstStep, step);
            before = matcher.pose()[1].rotation;
            jumped = jumped || matcher.transitions() > transitions;
        }
        check(jumped && matcher.rangeName() == "loco/left", "a new trajectory makes the matcher jump");
        // Playing alone the leg moves at most 0.4 * 0.05 = 0.02 rad a frame;
        // an un-blended jump between the two swing axes would be ~0.4 rad.
        check(worstStep < 0.05f, "inertialized jump has no pop (step " + std::to_string(worstStep) + ")");

        // The offset decays: after a second the pose is the database's.
        for (int i = 0; i < 60; ++i) matcher.update(dt);
        const glm::quat expected = db->rotation(matcher.frame(), 1);
        check(angleBetween(matcher.pose()[1].rotation, expected) < 0.03f, "transition offset decays to zero");

        // Holding one trajectory for many seconds never runs off a range.
        for (int i = 0; i < 600; ++i) {
            matcher.update(dt);
            check(matcher.frame() < 240 && matcher.rangeName() == "loco/left", "matcher stays inside the range");
        }
        check(near(matcher.rootVelocity(), glm::vec3{1, 0, 0}), "root velocity follows the playing range");

        // Tag filtering and one-shot action locks.
        matcher.setRangeTag("loco");
        matcher.requestSearch();
        matcher.update(dt);
        check(matcher.rangeName() == "loco/left", "tag filter keeps the allowed range");
        check(matcher.findRange("loco/") != nullptr && matcher.findRange("action/") == nullptr,
              "range lookup matches a tag prefix");
        matcher.playRange("loco/left");
        check(matcher.rangeName() == "loco/left" && !matcher.rangeFinished(), "playRange locks the range");
        for (int i = 0; i < 150; ++i)
            matcher.update(dt);
        check(matcher.rangeFinished(), "a locked range reports its end");
        matcher.clearRangeLock();
        check(!matcher.rangeFinished(), "clearing the lock resumes searching");

        // A locked range can start part-way in (a get-up from its lying
        // frame), and a start past the end holds the last frame.
        matcher.playRange("loco/left", 40);
        const uint32_t started = matcher.frame();
        matcher.playRange("loco/left", 0);
        const uint32_t first = matcher.frame();
        check(started == first + 40, "playRange starts the given frames into the range");
        matcher.playRange("loco/left", 1000000);
        check(matcher.rangeName() == "loco/left", "an out-of-range start stays inside the range");
        matcher.update(dt);
        check(matcher.rangeFinished(), "a start past the end holds the last frame");
        matcher.clearRangeLock();
    }
}

namespace {
    void testMotionMatcherLuau() {
        World world;
        AnimationSystem system{world};
        LuauRuntime runtime{world, std::chrono::milliseconds{500}};
        auto db = std::make_shared<const MotionDatabase>(syntheticMotion());
        runtime.setMotionDatabases([&](std::string_view id) -> std::shared_ptr<const MotionDatabase> {
            return id == "motion-id" ? db : nullptr;
        });
        const std::string script = runtime.execute(R"(
            local matcher = Instance.new("MotionMatcher")
            matcher.Parent = game.World
            assert(matcher.Enabled == true and matcher.Database == "")
            assert(not pcall(function() matcher:SetTrajectory({}, {}) end), "needs a database first")
            assert(not pcall(function() matcher:LoadDatabase("missing") end))
            matcher:LoadDatabase("motion-id")
            assert(matcher.Database == "motion-id")
            assert(#matcher.TrajectoryTimes == 1 and math.abs(matcher.TrajectoryTimes[1] - 0.5) < 1e-6)
            matcher.SearchInterval = 0.05
            assert(math.abs(matcher.SearchInterval - 0.05) < 1e-6)
            assert(not pcall(function() matcher.SearchInterval = -1 end))
            assert(not pcall(function() matcher:SetTrajectory({ 1 }, {}) end), "entries must be Vector3")
            matcher:SetTrajectory({ Vector3.new(0.5, 0, 0) }, { Vector3.new(1, 0, 0) })
            matcher:Reset(10)
            assert(matcher.CurrentRange == "loco/ahead" and matcher.CurrentFrame == 10)
            matcher:SetRangeTag("loco")
            assert(matcher.RangeTag == "loco")
            matcher:PlayRange("loco/left")
            assert(matcher.CurrentRange == "loco/left" and not matcher.RangeFinished)
            matcher:ClearRangeLock()
        )", "motion_matcher.luau");
        check(script.empty(), "MotionMatcher Luau: " + script);
        for (int i = 0; i < 30; ++i)
            system.update(1.0f / 60.0f);
        check(system.takeDiagnostics().empty(), "matcher without a mesh parent is a quiet no-op");
        // Not under a skinned MeshPart: the matcher does not advance either.
        const std::string after = runtime.execute(R"(
            local matcher = game.World:FindFirstChild("MotionMatcher")
            assert(matcher.CurrentFrame == 120, "playRange moved to the action start")
            assert(matcher.BoundJointCount == 0)
        )", "motion_matcher_after.luau");
        check(after.empty(), "MotionMatcher Luau after: " + after);
    }
}

namespace {
    // AnimationTest motion <db.yorkmotion> <rig.glb>: drives a scripted stick
    // route through the real matcher with a spring root (the same model as
    // game/projects/human/src/locomotion.luau) and prints quality numbers.
    // Not part of ctest: it reads a game asset.
    struct SpringRoot {
        glm::vec3 position{0.0f}, velocity{0.0f}, acceleration{0.0f};
        float yaw{0.0f}, yawRate{0.0f};
    };

    float wrapAngle(const float a) {
        return std::remainder(a, 2.0f * glm::pi<float>());
    }

    void springVelocity(glm::vec3 &x, glm::vec3 &v, glm::vec3 &a, const glm::vec3 &goal, const float halfLife,
                        const float dt) {
        const float y = 2.0f * 0.69314718f / halfLife;
        const glm::vec3 j0 = v - goal;
        const glm::vec3 j1 = a + j0 * y;
        const float e = std::exp(-y * dt);
        x += j1 * ((1.0f - e) / (y * y)) + j0 * ((1.0f - e) / y) - j1 * (e * dt / y) + goal * dt;
        v = (j0 + j1 * dt) * e + goal;
        a = (a - j1 * (y * dt)) * e;
    }

    void springAngle(float &x, float &v, const float goal, const float halfLife, const float dt) {
        const float y = 2.0f * 0.69314718f / halfLife;
        const float j0 = wrapAngle(x - goal);
        const float j1 = v + j0 * y;
        const float e = std::exp(-y * dt);
        x = wrapAngle(goal + e * (j0 + j1 * dt));
        v = e * (v - j1 * y * dt);
    }

    // York yaw: 0 faces -Z, positive turns toward +X. The rig faces +Z.
    glm::vec3 forwardOf(const float yaw) { return {std::sin(yaw), 0.0f, -std::cos(yaw)}; }
    glm::quat modelYaw(const float yaw) { return glm::angleAxis(glm::pi<float>() - yaw, glm::vec3{0, 1, 0}); }

    int motionBench(const std::string &databasePath, const std::string &rigPath) {
        std::ifstream file{databasePath, std::ios::binary};
        if (!file) throw std::runtime_error("cannot read " + databasePath);
        const std::string bytes{std::istreambuf_iterator<char>{file}, {}};
        auto parseStart = std::chrono::steady_clock::now();
        auto db = std::make_shared<const MotionDatabase>(MotionDatabase::parse(bytes));
        const double parseMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - parseStart).count();
        const types::VisualAssetBundle bundle = assets::GltfImporter{}.load(rigPath);
        check(!bundle.skins.empty(), "rig has a skin");
        const Skeleton skeleton{bundle.skins.front()};
        std::vector<std::optional<uint32_t>> map;
        std::size_t bound = 0;
        for (const std::string &name : db->jointNames()) {
            map.push_back(skeleton.findJoint(name));
            bound += map.back().has_value();
        }
        const auto footL = *skeleton.findJoint("foot.L"), footR = *skeleton.findJoint("foot.R");

        MotionMatcher matcher{db};
        const auto envFloat = [](const char *name, const float fallback) {
            const char *value = std::getenv(name);
            return value ? std::strtof(value, nullptr) : fallback;
        };
        matcher.settings().searchInterval = envFloat("YORK_MM_INTERVAL", matcher.settings().searchInterval);
        matcher.settings().switchMargin = envFloat("YORK_MM_MARGIN", matcher.settings().switchMargin);
        matcher.settings().blendHalfLife = envFloat("YORK_MM_BLEND", matcher.settings().blendHalfLife);
        const float walkSpeed = envFloat("YORK_MM_WALK", 1.3f), jogSpeed = envFloat("YORK_MM_JOG", 2.0f);
        SpringRoot root;
        struct { glm::vec3 position{0.0f}; float yaw{0.0f}; } display;
        const char *syncEnv = std::getenv("YORK_MM_SYNC");
        const bool sync = syncEnv == nullptr || std::string_view{syncEnv} != "0";
        const float adjustHalfLife = envFloat("YORK_MM_ADJUST", 0.2f);
        const float adjustRatio = envFloat("YORK_MM_RATIO", 0.5f);
        const float dt = 1.0f / 60.0f, velocityHalfLife = 0.27f, facingHalfLife = 0.22f;
        // (seconds, local stick direction relative to the camera at yaw 0, speed)
        struct Leg { float until; glm::vec2 stick; float speed; const char *what; };
        const std::vector<Leg> route{
            {2.0f, {0, 0}, 0.0f, "idle"},                {5.0f, {0, 1}, walkSpeed, "walk forward"},
            {8.0f, {1, 0}, walkSpeed, "turn 90 right"},  {11.0f, {1, 0}, jogSpeed, "jog"},
            {12.5f, {0, 0}, 0.0f, "stop"},               {15.0f, {-1, 0}, walkSpeed, "turn 180, walk"},
            {17.0f, {0, -1}, walkSpeed, "turn 90"},      {20.0f, {0, 0}, 0.0f, "idle"},
        };
        std::vector<JointTransform> locals = skeleton.restPose();
        std::vector<glm::mat4> model(skeleton.jointCount());
        glm::vec3 lastFoot[2]{};
        bool lastPlanted[2]{};
        double slide[2]{}, plantedTime[2]{};
        double searchMs = 0.0, speedError = 0.0;
        uint64_t searchesBefore = 0;
        int frames = 0;
        std::size_t leg = 0;
        std::string lastRange;
        std::vector<std::string> visited;
        for (float t = 0.0f; t < route.back().until; t += dt, ++frames) {
            while (t >= route[leg].until) ++leg;
            const Leg &now = route[leg];
            glm::vec3 goal{0.0f};
            float goalYaw = root.yaw;
            if (glm::length(now.stick) > 0.0f) {
                // Camera at yaw 0: stick up = -Z, right = +X.
                const glm::vec3 wish = glm::normalize(glm::vec3{now.stick.x, 0.0f, -now.stick.y});
                goal = wish * now.speed;
                goalYaw = std::atan2(wish.x, -wish.z);
            }
            glm::vec3 moved{0.0f};
            springVelocity(moved, root.velocity, root.acceleration, goal, velocityHalfLife, dt);
            root.position += moved;
            springAngle(root.yaw, root.yawRate, goalYaw, facingHalfLife, dt);

            // Trajectory in the rig's local space.
            // The trajectory is the spring root's future, seen from the
            // displayed character (which may lag it slightly).
            std::vector<glm::vec3> positions, directions;
            const glm::quat inverse = glm::inverse(modelYaw(display.yaw));
            for (const float ahead : db->trajectoryTimes()) {
                glm::vec3 x{0.0f}, v = root.velocity, a = root.acceleration;
                springVelocity(x, v, a, goal, velocityHalfLife, ahead);
                float yaw = root.yaw, rate = root.yawRate;
                springAngle(yaw, rate, goalYaw, facingHalfLife, ahead);
                positions.push_back(inverse * (root.position + x - display.position));
                directions.push_back(inverse * forwardOf(yaw));
            }
            matcher.setTrajectory(positions, directions);
            const auto start = std::chrono::steady_clock::now();
            searchesBefore = matcher.searches();
            matcher.update(dt);
            if (matcher.searches() > searchesBefore)
                searchMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            // Holden's synchronization: move the character by the clip's own
            // root motion, then pull it toward the spring root.
            if (sync) {
                display.position += modelYaw(display.yaw) * matcher.rootVelocity() * dt;
                display.yaw = wrapAngle(display.yaw - matcher.rootYawRate() * dt);
                const float gain = 1.0f - std::exp(-0.69314718f * dt / adjustHalfLife);
                // Holden's ratio clamp: correct by at most adjustRatio of the
                // clip's own motion this frame, so planted feet are not dragged.
                glm::vec3 correction = (root.position - display.position) * gain;
                const float clipStep = glm::length(matcher.rootVelocity()) * dt;
                const float maxStep = adjustRatio * clipStep;
                if (glm::length(correction) > maxStep && glm::length(correction) > 0.0f)
                    correction *= maxStep / glm::length(correction);
                display.position += correction;
                float turn = wrapAngle(root.yaw - display.yaw) * gain;
                const float maxTurn = adjustRatio * std::abs(matcher.rootYawRate()) * dt + 0.5f * dt;
                turn = std::clamp(turn, -maxTurn, maxTurn);
                display.yaw = wrapAngle(display.yaw + turn);
                const glm::vec3 gap = display.position - root.position;
                if (glm::length(gap) > 0.5f) display.position = root.position + gap * (0.5f / glm::length(gap));
            } else {
                display.position = root.position;
                display.yaw = root.yaw;
            }
            if (matcher.rangeName() != lastRange) {
                lastRange = matcher.rangeName();
                if (visited.empty() || visited.back() != lastRange) visited.push_back(lastRange);
            }

            for (std::size_t j = 0; j < map.size(); ++j) {
                if (!map[j]) continue;
                locals[*map[j]].rotation = matcher.pose()[j].rotation;
                if (j == 0) locals[*map[j]].translation = matcher.pose()[j].translation;
            }
            skeleton.modelMatrices(locals, model);
            const glm::quat rotation = modelYaw(display.yaw);
            const uint8_t contacts = matcher.contacts();
            for (int side = 0; side < 2; ++side) {
                const glm::vec3 foot = display.position + rotation * glm::vec3{model[side ? footR : footL][3]};
                const bool planted = (contacts & (side ? 2 : 1)) != 0;
                if (planted && lastPlanted[side]) {
                    slide[side] += glm::length(glm::vec2{foot.x - lastFoot[side].x, foot.z - lastFoot[side].z});
                    plantedTime[side] += dt;
                }
                lastFoot[side] = foot;
                lastPlanted[side] = planted;
            }
            const glm::vec3 clipVelocity = rotation * matcher.rootVelocity();
            {
                // Per-segment report: dominant range, direction agreement.
                static std::size_t reported = 0;
                static std::map<std::string, int> counts;
                static double angle = 0.0, clipSpeed = 0.0;
                static int moving = 0, segFrames = 0;
                static uint64_t segTransitions = 0, segStart = 0;
                static double segSlide = 0.0, segPlanted = 0.0, slideMark = 0.0, plantedMark = 0.0;
                clipSpeed += glm::length(glm::vec2{clipVelocity.x, clipVelocity.z});
                counts[matcher.rangeName()]++;
                ++segFrames;
                const glm::vec2 a{clipVelocity.x, clipVelocity.z}, b{root.velocity.x, root.velocity.z};
                if (glm::length(a) > 0.3f && glm::length(b) > 0.3f) {
                    angle += std::acos(std::clamp(glm::dot(glm::normalize(a), glm::normalize(b)), -1.0f, 1.0f));
                    ++moving;
                }
                const bool last = t + dt >= now.until;
                if (last && reported == leg) {
                    std::string best; int bestCount = 0;
                    for (auto &[name, count] : counts) if (count > bestCount) { best = name; bestCount = count; }
                    std::cout << "  " << now.what << ": mostly " << best << " (" << 100 * bestCount / segFrames
                              << "%), clip-vs-root direction " << (moving ? glm::degrees(angle / moving) : 0.0)
                              << " deg over " << moving << " moving frames, root speed "
                              << glm::length(b) << ", clip speed " << clipSpeed / segFrames << ", jumps/s "
                              << (matcher.transitions() - segTransitions) / (segFrames * dt) << ", slide "
                              << 100.0 * (slide[0] + slide[1] - slideMark) /
                                     std::max(1e-6, plantedTime[0] + plantedTime[1] - plantedMark)
                              << " cm/s\n";
                    counts.clear(); angle = 0.0; moving = 0; segFrames = 0; clipSpeed = 0.0; ++reported;
                    segTransitions = matcher.transitions();
                    slideMark = slide[0] + slide[1];
                    plantedMark = plantedTime[0] + plantedTime[1];
                    (void)segStart; (void)segSlide; (void)segPlanted;
                }
            }
            speedError += std::abs(glm::length(glm::vec2{clipVelocity.x, clipVelocity.z}) -
                                   glm::length(glm::vec2{root.velocity.x, root.velocity.z}));
        }
        std::cout << "database: " << db->frameCount() << " frames, " << db->ranges().size() << " ranges, "
                  << db->featureCount() << " features, parsed in " << parseMs << " ms\n"
                  << "rig joints bound: " << bound << "/" << db->jointCount() << "\n"
                  << "searches: " << matcher.searches() << ", mean " << searchMs / std::max<uint64_t>(1, matcher.searches())
                  << " ms; transitions: " << matcher.transitions() << " ("
                  << matcher.transitions() / (frames * dt) << "/s)\n"
                  << "planted-foot slide: L " << 100.0 * slide[0] / std::max(1e-6, plantedTime[0]) << " cm/s, R "
                  << 100.0 * slide[1] / std::max(1e-6, plantedTime[1]) << " cm/s (planted "
                  << 100.0 * (plantedTime[0] + plantedTime[1]) / (2.0 * frames * dt) << "% of the time)\n"
                  << "sync " << (sync ? "on" : "off") << ", final display-root gap "
                  << glm::length(display.position - root.position) << " m\n"
                  << "mean |clip speed - root speed|: " << speedError / frames << " m/s\n"
                  << "ranges in order:";
        for (const auto &name : visited) std::cout << ' ' << name;
        std::cout << "\nfinal root " << root.position.x << ", " << root.position.z << "\n";
        return 0;
    }
}

namespace {
    // A masked Action track over a Movement one: weight * mask on each joint,
    // the rest falls through to the track underneath.
    void testJointMask() {
        World world;
        AnimationSystem system{world};
        LuauRuntime runtime{world, std::chrono::milliseconds{500}};
        const auto base = holdClip("Base", "A", types::AnimationProperty::Translation, {2, 0, 0, 0});
        const auto wave = holdClip("Wave", "A", types::AnimationProperty::Translation, {10, 0, 0, 0});
        runtime.setAnimationClips([&](std::string_view key) -> std::shared_ptr<const AnimationClip> {
            return key == "base" ? base : key == "wave" ? wave : nullptr;
        });
        const std::string setup = runtime.execute(R"(
            local rig = Instance.new("Instance")
            rig.Name = "Rig"
            rig.Parent = game.World
            local a = Instance.new("Part")
            a.Name = "A"
            a.Parent = rig
            local animator = Instance.new("Animator")
            animator.Parent = rig
            local base = animator:LoadAnimation("base")
            base.Priority = Enum.AnimationPriority.Movement
            base:Play(0)
            local wave = animator:LoadAnimation("wave")
            wave.Priority = Enum.AnimationPriority.Action
            wave:SetJointWeights({ A = 0.5 }, 0)
            assert(wave:GetJointWeight("A") == 0.5 and wave:GetJointWeight("Other") == 0)
            assert(not pcall(function() wave:SetJointWeights({ 1, 2 }) end))
            assert(wave:GetJointWeight("A") == 0.5, "a rejected mask leaves the old one")
            wave:Play(0)
        )", "mask_setup.luau");
        check(setup.empty(), "mask setup: " + setup);
        system.update(0.016f);
        const std::string half = runtime.execute(R"(
            local x = game.World:FindFirstChild("Rig"):FindFirstChild("A").Position.X
            assert(math.abs(x - 6) < 1e-4, "half-masked wave lands halfway: " .. x)
            for _, track in game.World:FindFirstChild("Rig"):FindFirstChild("Animator"):GetPlayingAnimationTracks() do
                if track.Name == "Wave" then track:SetJointWeight("A", 0) end
            end
        )", "mask_half.luau");
        check(half.empty(), "mask half: " + half);
        system.update(0.016f);
        const std::string none = runtime.execute(R"(
            local x = game.World:FindFirstChild("Rig"):FindFirstChild("A").Position.X
            assert(math.abs(x - 2) < 1e-4, "zero mask leaves the base: " .. x)
        )", "mask_none.luau");
        check(none.empty(), "mask none: " + none);
    }
}

int main(int argc, char **argv) {
    if (const auto *bench = std::getenv("YORK_FRAME_PACKET_BENCHMARK")) {
        try {
            const int count = std::stoi(bench);
            if (count < 128 || count > 100000) return 2;
            benchmarkIncrementalDrawPackets(count);
            return 0;
        } catch (const std::exception &e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
    if (argc == 4 && std::string_view{argv[1]} == "motion") {
        try {
            return motionBench(argv[2], argv[3]);
        } catch (const std::exception &error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    try {
        testMotionDatabase();
        testMotionImport();
        testMotionMatcher();
        testMotionMatcherLuau();
        testJointMask();
        testSampling();
        testTrack();
        testPriorityBlending();
        testMotor();
        testCamera();
        testSinkChanges();
        testBindPose();
        testIncrementalJointMatrices();
        testIncrementalDrawPackets();
        testDrawPacketListenerLifetime();
        testStains();
        testHandCurl();
        testCloth();
        testMorphs();
        const types::VisualAssetBundle bundle = assets::GltfImporter{}.load(YORK_ANIMATION_TEST_DATA "/simple_skin.gltf");
        testSkinning(bundle);
        testAnimatorOnMesh(bundle);
        testCookRoundTrip(bundle);
        testAnimationDocument();
        testReflection();
        testLuau();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "animation ok\n";
    return 0;
}
