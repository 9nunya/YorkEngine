#include "engine/animation/motion_import.hxx"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>

#include "engine/animation/animation_clip.hxx"

namespace york::engine {
    namespace {
        constexpr std::size_t kNoParent = std::numeric_limits<std::size_t>::max();
        // foot positions (6), foot velocities (6), hips velocity (3).
        constexpr uint32_t kFeaturePrefix = 15;
        constexpr float kTrajectoryDirectionFallback = 1.0f;

        [[noreturn]] void fail(const std::string &message) {
            throw std::runtime_error("motion import: " + message);
        }

        [[nodiscard]] std::string trim(std::string value) {
            const auto notSpace = [](const unsigned char character) { return std::isspace(character) == 0; };
            value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
            value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
            return value;
        }

        [[nodiscard]] glm::vec3 flatForward(const glm::quat &rotation) {
            glm::vec3 forward = glm::rotate(rotation, glm::vec3{0.0f, 0.0f, 1.0f});
            forward.y = 0.0f;
            const float length = glm::length(forward);
            if (!(length > 1.0e-6f) || !std::isfinite(length))
                return {0.0f, 0.0f, 1.0f};
            return forward / length;
        }

        // Edge-clamped Gaussian, the same shape build_motion_db.py uses for the
        // simulation root. sigma is in frames.
        [[nodiscard]] std::vector<glm::vec3> smooth(const std::vector<glm::vec3> &values, const float sigma) {
            if (sigma <= 0.0f || values.empty())
                return values;
            const auto radius = static_cast<int>(std::ceil(sigma * 3.0f));
            std::vector<float> kernel(static_cast<std::size_t>(radius) * 2 + 1);
            float total = 0.0f;
            for (int i = -radius; i <= radius; ++i) {
                const float weight = std::exp(-0.5f * std::pow(static_cast<float>(i) / sigma, 2.0f));
                kernel[static_cast<std::size_t>(i + radius)] = weight;
                total += weight;
            }
            for (float &weight : kernel)
                weight /= total;
            std::vector<glm::vec3> out(values.size(), glm::vec3{0.0f});
            for (std::size_t i = 0; i < values.size(); ++i)
                for (int k = -radius; k <= radius; ++k) {
                    const std::size_t source = static_cast<std::size_t>(
                        std::clamp(static_cast<int>(i) + k, 0, static_cast<int>(values.size()) - 1));
                    out[i] += values[source] * kernel[static_cast<std::size_t>(k + radius)];
                }
            return out;
        }

        // numpy.gradient with unit spacing, scaled by 1 / dt.
        [[nodiscard]] std::vector<glm::vec3> gradient(const std::vector<glm::vec3> &values, const float dt) {
            std::vector<glm::vec3> out(values.size(), glm::vec3{0.0f});
            if (values.size() < 2)
                return out;
            const float inverse = 1.0f / dt;
            out.front() = (values[1] - values[0]) * inverse;
            out.back() = (values.back() - values[values.size() - 2]) * inverse;
            for (std::size_t i = 1; i + 1 < values.size(); ++i)
                out[i] = (values[i + 1] - values[i - 1]) * (0.5f * inverse);
            return out;
        }

        [[nodiscard]] std::vector<float> gradient(const std::vector<float> &values, const float dt) {
            std::vector<float> out(values.size(), 0.0f);
            if (values.size() < 2)
                return out;
            const float inverse = 1.0f / dt;
            out.front() = (values[1] - values[0]) * inverse;
            out.back() = (values.back() - values[values.size() - 2]) * inverse;
            for (std::size_t i = 1; i + 1 < values.size(); ++i)
                out[i] = (values[i + 1] - values[i - 1]) * (0.5f * inverse);
            return out;
        }

        struct Binding {
            std::size_t skeletonJoint{};
            // Index in the database's joint list, or kNoParent for a root.
            std::size_t parent{kNoParent};
        };

        struct Scene {
            std::vector<std::string> names;
            std::vector<Binding> joints;
            // Parents before children.
            std::vector<std::size_t> order;
        };

        [[nodiscard]] Scene bindDatabase(const std::vector<std::string> &names, const Skeleton &skeleton) {
            Scene scene;
            scene.names = names;
            std::unordered_map<std::string, std::size_t> byName;
            for (std::size_t j = 0; j < names.size(); ++j)
                if (!byName.emplace(names[j], j).second)
                    fail("the database lists joint '" + names[j] + "' more than once");
            scene.joints.resize(names.size());
            for (std::size_t j = 0; j < names.size(); ++j) {
                const auto joint = skeleton.findJoint(names[j]);
                if (!joint)
                    fail("the rig has no joint named '" + names[j] + "'");
                scene.joints[j].skeletonJoint = *joint;
                if (const auto parent = skeleton.parent(*joint)) {
                    const auto found = byName.find(skeleton.jointName(*parent));
                    if (found == byName.end())
                        fail("database joint '" + names[j] + "' is parented to '" + skeleton.jointName(*parent) +
                             "', which the database does not store");
                    scene.joints[j].parent = found->second;
                }
            }
            if (scene.joints.front().parent != kNoParent)
                fail("database joint '" + names.front() + "' is not a root joint on the rig");
            scene.order.reserve(names.size());
            std::vector<bool> done(names.size(), false);
            while (scene.order.size() < names.size()) {
                bool progress = false;
                for (std::size_t j = 0; j < names.size(); ++j) {
                    if (done[j])
                        continue;
                    const std::size_t parent = scene.joints[j].parent;
                    if (parent != kNoParent && !done[parent])
                        continue;
                    done[j] = true;
                    scene.order.push_back(j);
                    progress = true;
                }
                if (!progress)
                    fail("the database's joint hierarchy has a cycle");
            }
            return scene;
        }

        // Forward kinematics for one frame. Local translations are used for
        // every joint except the database root, whose translation is the
        // model-space hips position supplied by the caller.
        void forwardKinematics(const Scene &scene, const std::vector<glm::quat> &localRotations,
                               const std::vector<glm::vec3> &localTranslations, const glm::vec3 &rootPosition,
                               std::vector<glm::quat> &worldRotations, std::vector<glm::vec3> &worldPositions) {
            for (const std::size_t j : scene.order) {
                const std::size_t parent = scene.joints[j].parent;
                if (parent == kNoParent) {
                    worldRotations[j] = localRotations[j];
                    worldPositions[j] = j == 0 ? rootPosition : localTranslations[j];
                } else {
                    worldRotations[j] = glm::normalize(worldRotations[parent] * localRotations[j]);
                    worldPositions[j] = worldPositions[parent] +
                                        glm::rotate(worldRotations[parent], localTranslations[j]);
                }
            }
        }

        [[nodiscard]] std::optional<std::size_t> jointIndex(const std::vector<std::string> &names,
                                                           const std::string_view name) {
            for (std::size_t j = 0; j < names.size(); ++j)
                if (names[j] == name)
                    return j;
            return std::nullopt;
        }
    }

    MotionDatabase::Data importAnimationIntoMotionDatabase(const MotionDatabase::Data &database,
                                                           const types::AnimationClipData &clip,
                                                           const Skeleton &skeleton, std::string rangeName) {
        if (database.joints.empty() || database.hips.empty())
            fail("the database has no frames");
        if (database.frameTime <= 0.0f || !std::isfinite(database.frameTime))
            fail("the database has no valid frame time");
        const std::size_t existingFrames = database.hips.size();
        const std::size_t existingJoints = database.joints.size();
        if (database.rotations.size() != existingFrames * existingJoints ||
            database.rootVelocity.size() != existingFrames ||
            database.rootYawRate.size() != existingFrames ||
            database.contacts.size() != existingFrames ||
            database.features.size() != existingFrames * database.featureCount ||
            database.featureOffset.size() != database.featureCount ||
            database.featureScale.size() != database.featureCount ||
            database.trajectoryTimes.size() != database.trajectoryPoints)
            fail("the database frame data is inconsistent");
        if (database.trajectoryOffset != kFeaturePrefix ||
            database.featureCount != kFeaturePrefix + 4u * database.trajectoryPoints)
            fail("this database uses a custom feature layout; import needs the standard foot, hip and "
                 "trajectory features");
        const auto footLeft = jointIndex(database.joints, "foot.L");
        const auto footRight = jointIndex(database.joints, "foot.R");
        if (!footLeft || !footRight)
            fail("the database needs 'foot.L' and 'foot.R' joints to compute contacts");

        const Scene scene = bindDatabase(database.joints, skeleton);
        const float frameTime = database.frameTime;
        const int importedFrames = std::max(1, static_cast<int>(std::llround(clip.duration / frameTime)));
        if (importedFrames > 50'000'000)
            fail("the clip is too long to import");
        const std::size_t joints = database.joints.size();
        const auto frames = static_cast<std::size_t>(importedFrames);

        const AnimationClip animation{clip};
        std::vector<std::vector<glm::quat>> localRotations(frames, std::vector<glm::quat>(joints));
        std::vector<std::vector<glm::vec3>> localTranslations(frames, std::vector<glm::vec3>(joints));
        std::vector<std::vector<glm::quat>> worldRotations(frames, std::vector<glm::quat>(joints));
        std::vector<glm::vec3> hipsWorld(frames);
        std::vector<glm::quat> hipsRotation(frames);

        std::vector<glm::quat> scratchRotations(joints);
        std::vector<glm::vec3> scratchPositions(joints);
        for (std::size_t frame = 0; frame < frames; ++frame) {
            const float time = static_cast<float>(frame) * frameTime;
            for (std::size_t j = 0; j < joints; ++j) {
                JointTransform local = skeleton.rest(scene.joints[j].skeletonJoint);
                if (const AnimationClip::Target *target = animation.findTarget(database.joints[j])) {
                    if (target->translation)
                        local.translation = glm::vec3{animation.sample(*target->translation, time)};
                    if (target->rotation)
                        local.rotation = quatFromXyzw(animation.sample(*target->rotation, time));
                    if (target->scale)
                        local.scale = glm::vec3{animation.sample(*target->scale, time)};
                }
                localRotations[frame][j] = glm::normalize(local.rotation);
                localTranslations[frame][j] = local.translation;
            }
            forwardKinematics(scene, localRotations[frame], localTranslations[frame],
                              localTranslations[frame][0], scratchRotations, scratchPositions);
            worldRotations[frame] = scratchRotations;
            hipsWorld[frame] = scratchPositions[0];
            hipsRotation[frame] = scratchRotations[0];
        }

        // The simulation root is the hips projected to the ground, facing the
        // body's smoothed forward (+Z), exactly as build_motion_db.py does.
        std::vector<glm::vec3> forward(frames);
        std::vector<glm::vec3> rootPosition(frames);
        for (std::size_t frame = 0; frame < frames; ++frame) {
            forward[frame] = flatForward(hipsRotation[frame]);
            rootPosition[frame] = {hipsWorld[frame].x, 0.0f, hipsWorld[frame].z};
        }
        forward = smooth(forward, 6.0f);
        rootPosition = smooth(rootPosition, 3.0f);
        std::vector<float> yaw(frames);
        std::vector<glm::quat> rootRotation(frames);
        for (std::size_t frame = 0; frame < frames; ++frame) {
            const float length = glm::length(forward[frame]);
            if (length > 1.0e-6f)
                forward[frame] /= length;
            else
                forward[frame] = {0.0f, 0.0f, kTrajectoryDirectionFallback};
            yaw[frame] = std::atan2(forward[frame].x, forward[frame].z);
            if (frame > 0) {
                while (yaw[frame] - yaw[frame - 1] > glm::pi<float>())
                    yaw[frame] -= 2.0f * glm::pi<float>();
                while (yaw[frame] - yaw[frame - 1] < -glm::pi<float>())
                    yaw[frame] += 2.0f * glm::pi<float>();
            }
            rootRotation[frame] = glm::angleAxis(yaw[frame], glm::vec3{0.0f, 1.0f, 0.0f});
        }

        std::vector<std::vector<glm::quat>> modelRotations(frames, std::vector<glm::quat>(joints));
        std::vector<glm::vec3> hips(frames);
        std::vector<std::vector<glm::vec3>> modelPositions(frames, std::vector<glm::vec3>(joints));
        for (std::size_t frame = 0; frame < frames; ++frame) {
            const glm::quat inverseRoot = glm::inverse(rootRotation[frame]);
            std::vector<glm::quat> jointWorld(joints);
            for (std::size_t j = 0; j < joints; ++j)
                jointWorld[j] = glm::normalize(inverseRoot * worldRotations[frame][j]);
            for (std::size_t j = 0; j < joints; ++j) {
                const std::size_t parent = scene.joints[j].parent;
                modelRotations[frame][j] = parent == kNoParent
                    ? jointWorld[j]
                    : glm::normalize(glm::inverse(jointWorld[parent]) * jointWorld[j]);
            }
            hips[frame] = glm::rotate(inverseRoot, hipsWorld[frame] - rootPosition[frame]);
            forwardKinematics(scene, modelRotations[frame], localTranslations[frame], hips[frame],
                              scratchRotations, modelPositions[frame]);
        }

        std::vector<std::vector<glm::vec3>> worldPositions(frames, std::vector<glm::vec3>(joints));
        for (std::size_t frame = 0; frame < frames; ++frame)
            for (std::size_t j = 0; j < joints; ++j)
                worldPositions[frame][j] = glm::rotate(rootRotation[frame], modelPositions[frame][j]) +
                                           rootPosition[frame];

        std::vector<std::vector<glm::vec3>> modelVelocity(frames, std::vector<glm::vec3>(joints));
        std::vector<float> leftSpeed(frames, 0.0f), rightSpeed(frames, 0.0f);
        std::vector<glm::vec3> column(frames);
        for (std::size_t j = 0; j < joints; ++j) {
            for (std::size_t frame = 0; frame < frames; ++frame)
                column[frame] = worldPositions[frame][j];
            const std::vector<glm::vec3> velocity = gradient(column, frameTime);
            for (std::size_t frame = 0; frame < frames; ++frame) {
                modelVelocity[frame][j] = glm::rotate(glm::inverse(rootRotation[frame]), velocity[frame]);
                if (j == *footLeft)
                    leftSpeed[frame] = glm::length(velocity[frame]);
                else if (j == *footRight)
                    rightSpeed[frame] = glm::length(velocity[frame]);
            }
        }
        const std::vector<glm::vec3> rootVelocityWorld = gradient(rootPosition, frameTime);
        std::vector<glm::vec3> rootVelocity(frames);
        for (std::size_t frame = 0; frame < frames; ++frame)
            rootVelocity[frame] = glm::rotate(glm::inverse(rootRotation[frame]), rootVelocityWorld[frame]);
        const std::vector<float> yawRate = gradient(yaw, frameTime);

        // Foot contacts: a foot low and slow (sole height from the ankle at rest).
        std::vector<glm::vec3> restTranslations(joints);
        for (std::size_t j = 0; j < joints; ++j)
            restTranslations[j] = skeleton.rest(scene.joints[j].skeletonJoint).translation;
        std::vector<glm::quat> identity(joints, glm::quat{1.0f, 0.0f, 0.0f, 0.0f});
        std::vector<glm::vec3> restWorld(joints);
        forwardKinematics(scene, identity, restTranslations, restTranslations[0], scratchRotations, restWorld);
        std::vector<uint8_t> contacts(frames, 0);
        for (std::size_t frame = 0; frame < frames; ++frame) {
            const float leftHeight = worldPositions[frame][*footLeft].y - restWorld[*footLeft].y;
            const float rightHeight = worldPositions[frame][*footRight].y - restWorld[*footRight].y;
            if (leftHeight < 0.04f && leftSpeed[frame] < 0.3f)
                contacts[frame] |= 1;
            if (rightHeight < 0.04f && rightSpeed[frame] < 0.3f)
                contacts[frame] |= 2;
        }

        // Features: foot positions and velocities, hips velocity, then the
        // future trajectory positions and directions. Same order and weights
        // as game/projects/human/tools/build_motion_db.py.
        std::vector<float> importedFeatures(frames * database.featureCount);
        for (std::size_t frame = 0; frame < frames; ++frame) {
            const std::size_t row = frame * database.featureCount;
            const glm::vec3 &left = modelPositions[frame][*footLeft];
            const glm::vec3 &right = modelPositions[frame][*footRight];
            importedFeatures[row + 0] = left.x;
            importedFeatures[row + 1] = left.y;
            importedFeatures[row + 2] = left.z;
            importedFeatures[row + 3] = right.x;
            importedFeatures[row + 4] = right.y;
            importedFeatures[row + 5] = right.z;
            for (int axis = 0; axis < 3; ++axis) {
                importedFeatures[row + 6 + axis] = modelVelocity[frame][*footLeft][axis];
                importedFeatures[row + 9 + axis] = modelVelocity[frame][*footRight][axis];
                importedFeatures[row + 12 + axis] = modelVelocity[frame][0][axis];
            }
            for (uint32_t point = 0; point < database.trajectoryPoints; ++point) {
                const auto ahead = static_cast<std::size_t>(std::max(
                    1.0f, std::round(database.trajectoryTimes[point] / frameTime)));
                const std::size_t future = std::min(frame + ahead, frames - 1);
                const glm::vec3 offset = glm::rotate(glm::inverse(rootRotation[frame]),
                                                     rootPosition[future] - rootPosition[frame]);
                const glm::vec3 direction = glm::rotate(
                    glm::inverse(rootRotation[frame]),
                    glm::rotate(rootRotation[future], glm::vec3{0.0f, 0.0f, 1.0f}));
                importedFeatures[row + kFeaturePrefix + 2 * point] = offset.x;
                importedFeatures[row + kFeaturePrefix + 2 * point + 1] = offset.z;
                importedFeatures[row + kFeaturePrefix + 2 * database.trajectoryPoints + 2 * point] =
                    direction.x;
                importedFeatures[row + kFeaturePrefix + 2 * database.trajectoryPoints + 2 * point + 1] =
                    direction.z;
            }
        }

        // Renormalize over the old and new frames so the matcher's squared
        // distances stay comparable across ranges.
        const std::size_t oldFrames = existingFrames;
        const std::size_t totalFrames = oldFrames + frames;
        const std::size_t features = database.featureCount;
        std::vector<float> raw(totalFrames * features);
        for (std::size_t frame = 0; frame < oldFrames; ++frame)
            for (std::size_t i = 0; i < features; ++i)
                raw[frame * features + i] = database.features[frame * features + i] *
                                                database.featureScale[i] +
                                            database.featureOffset[i];
        std::copy(importedFeatures.begin(), importedFeatures.end(), raw.begin() +
                  static_cast<std::ptrdiff_t>(oldFrames * features));

        std::vector<float> offset(features, 0.0f);
        for (std::size_t i = 0; i < features; ++i) {
            double sum = 0.0;
            for (std::size_t frame = 0; frame < totalFrames; ++frame)
                sum += raw[frame * features + i];
            offset[i] = static_cast<float>(sum / static_cast<double>(totalFrames));
        }
        std::vector<float> scale(features, 1.0f);
        const std::array<std::pair<std::size_t, std::size_t>, 5> groups{{
            {0, 6}, {6, 12}, {12, 15},
            {kFeaturePrefix, kFeaturePrefix + 2 * database.trajectoryPoints},
            {kFeaturePrefix + 2 * database.trajectoryPoints,
             kFeaturePrefix + 4 * database.trajectoryPoints},
        }};
        const std::array<float, 5> weights{0.75f, 1.0f, 1.0f, 1.0f, 1.5f};
        for (std::size_t group = 0; group < groups.size(); ++group) {
            const auto [begin, end] = groups[group];
            float meanStd = 0.0f;
            for (std::size_t i = begin; i < end; ++i) {
                double variance = 0.0;
                for (std::size_t frame = 0; frame < totalFrames; ++frame) {
                    const double delta = raw[frame * features + i] - offset[i];
                    variance += delta * delta;
                }
                meanStd += static_cast<float>(
                    std::sqrt(variance / static_cast<double>(totalFrames)));
            }
            meanStd /= static_cast<float>(end - begin);
            for (std::size_t i = begin; i < end; ++i)
                scale[i] = std::max(meanStd, 1.0e-4f) / weights[group];
        }
        std::vector<float> normalized(totalFrames * features);
        for (std::size_t frame = 0; frame < totalFrames; ++frame)
            for (std::size_t i = 0; i < features; ++i)
                normalized[frame * features + i] = (raw[frame * features + i] - offset[i]) / scale[i];

        MotionDatabase::Data result = database;
        result.hips.reserve(totalFrames);
        result.rotations.reserve(totalFrames * joints);
        result.rootVelocity.reserve(totalFrames);
        result.rootYawRate.reserve(totalFrames);
        result.contacts.reserve(totalFrames);
        for (std::size_t frame = 0; frame < frames; ++frame) {
            result.hips.push_back(hips[frame]);
            for (const glm::quat &rotation : modelRotations[frame])
                result.rotations.push_back(rotation);
            result.rootVelocity.push_back(rootVelocity[frame]);
            result.rootYawRate.push_back(yawRate[frame]);
            result.contacts.push_back(contacts[frame]);
        }
        result.features = std::move(normalized);
        result.featureOffset = std::move(offset);
        result.featureScale = std::move(scale);

        std::string name = trim(std::move(rangeName));
        if (name.empty())
            name = trim(clip.name);
        if (name.empty())
            name = "Imported";
        const auto taken = [&](const std::string &candidate) {
            return std::any_of(result.ranges.begin(), result.ranges.end(),
                               [&](const MotionDatabase::Range &range) { return range.name == candidate; });
        };
        if (taken(name))
            for (int suffix = 2;; ++suffix) {
                const std::string candidate = name + " " + std::to_string(suffix);
                if (!taken(candidate)) {
                    name = candidate;
                    break;
                }
            }
        result.ranges.push_back({static_cast<uint32_t>(oldFrames), static_cast<uint32_t>(totalFrames),
                                 std::move(name)});
        return result;
    }
}
