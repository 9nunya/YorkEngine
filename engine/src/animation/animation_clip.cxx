#include "engine/animation/animation_clip.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include <glm/gtc/matrix_transform.hpp>

namespace york::engine {
    namespace {
        [[nodiscard]] glm::vec4 normalizedQuat(const glm::vec4 &value) {
            const float length = glm::length(value);
            return length > 1.0e-8f ? value / length : glm::vec4{0.0f, 0.0f, 0.0f, 1.0f};
        }

        // Shortest-arc spherical interpolation on xyzw quaternions.
        [[nodiscard]] glm::vec4 slerpXyzw(const glm::vec4 &from, glm::vec4 to, const float t) {
            if (glm::dot(from, to) < 0.0f)
                to = -to;
            const glm::quat result = glm::slerp(quatFromXyzw(from), quatFromXyzw(to), t);
            return normalizedQuat({result.x, result.y, result.z, result.w});
        }

        void validate(const types::AnimationChannelData &channel, const std::string &clip) {
            const std::size_t perKey =
                channel.interpolation == types::AnimationInterpolation::CubicSpline ? 3 : 1;
            if (channel.times.empty() || channel.values.size() != channel.times.size() * perKey)
                throw std::invalid_argument("animation '" + clip + "' channel '" + channel.target +
                                            "' has mismatched key and value counts");
            for (std::size_t key = 0; key < channel.times.size(); ++key)
                if (!std::isfinite(channel.times[key]) ||
                    (key > 0 && channel.times[key] < channel.times[key - 1]))
                    throw std::invalid_argument("animation '" + clip + "' channel '" + channel.target +
                                                "' has keyframe times out of order");
            for (const glm::vec4 &value : channel.values)
                if (!std::isfinite(value.x) || !std::isfinite(value.y) ||
                    !std::isfinite(value.z) || !std::isfinite(value.w))
                    throw std::invalid_argument("animation '" + clip + "' channel '" + channel.target +
                                                "' has a non-finite value");
        }
    }

    glm::mat4 JointTransform::matrix() const {
        return glm::translate(glm::mat4{1.0f}, translation) * glm::mat4_cast(rotation) *
               glm::scale(glm::mat4{1.0f}, scale);
    }

    AnimationClip::AnimationClip(types::AnimationClipData data)
        : name_{std::move(data.name)}, channels_{std::move(data.channels)} {
        std::unordered_map<std::string, std::size_t> targetIndex;
        const auto targetFor = [&](const std::string &name) -> Target & {
            const auto [found, inserted] = targetIndex.try_emplace(name, targets_.size());
            if (inserted)
                targets_.push_back({.name = name});
            return targets_[found->second];
        };

        for (std::size_t index = 0; index < channels_.size(); ++index) {
            const types::AnimationChannelData &channel = channels_[index];
            validate(channel, name_);
            length_ = std::max(length_, channel.times.back());
            Target &target = targetFor(channel.target);
            const auto channelIndex = static_cast<uint32_t>(index);
            switch (channel.property) {
                case types::AnimationProperty::Translation: target.translation = channelIndex; break;
                case types::AnimationProperty::Rotation: target.rotation = channelIndex; break;
                case types::AnimationProperty::Scale: target.scale = channelIndex; break;
                case types::AnimationProperty::FieldOfView: target.fieldOfView = channelIndex; break;
            }
        }
        for (const types::AnimationRestData &rest : data.rest) {
            const auto found = targetIndex.find(rest.target);
            if (found == targetIndex.end())
                continue;
            Target &target = targets_[found->second];
            target.rest = {rest.translation, glm::normalize(rest.rotation), rest.scale};
            target.parentRotation = glm::normalize(rest.parentRotation);
        }
    }

    const AnimationClip::Target *AnimationClip::findTarget(const std::string_view name) const {
        for (const Target &target : targets_)
            if (target.name == name)
                return &target;
        return nullptr;
    }

    glm::vec4 AnimationClip::sample(const uint32_t channelIndex, const float time) const {
        const types::AnimationChannelData &channel = channels_.at(channelIndex);
        const bool rotation = channel.property == types::AnimationProperty::Rotation;
        const bool cubic = channel.interpolation == types::AnimationInterpolation::CubicSpline;
        const auto value = [&](const std::size_t key) {
            return cubic ? channel.values[key * 3 + 1] : channel.values[key];
        };
        const std::vector<float> &times = channel.times;
        const auto finish = [&](const glm::vec4 &result) {
            return rotation ? normalizedQuat(result) : result;
        };

        if (times.size() == 1 || time <= times.front())
            return finish(value(0));
        if (time >= times.back())
            return finish(value(times.size() - 1));

        // First key strictly after `time`; the previous key is at or before it.
        const auto upper = std::upper_bound(times.begin(), times.end(), time);
        const std::size_t next = static_cast<std::size_t>(upper - times.begin());
        const std::size_t previous = next - 1;
        const float span = times[next] - times[previous];
        if (channel.interpolation == types::AnimationInterpolation::Step || span <= 0.0f)
            return finish(value(previous));
        const float t = (time - times[previous]) / span;

        if (!cubic) {
            if (rotation)
                return slerpXyzw(value(previous), value(next), t);
            return glm::mix(value(previous), value(next), t);
        }

        // glTF cubic Hermite: tangents are scaled by the key interval.
        const glm::vec4 p0 = channel.values[previous * 3 + 1];
        const glm::vec4 m0 = channel.values[previous * 3 + 2] * span;
        const glm::vec4 p1 = channel.values[next * 3 + 1];
        const glm::vec4 m1 = channel.values[next * 3] * span;
        const float t2 = t * t;
        const float t3 = t2 * t;
        const glm::vec4 result = (2.0f * t3 - 3.0f * t2 + 1.0f) * p0 + (t3 - 2.0f * t2 + t) * m0 +
                                 (-2.0f * t3 + 3.0f * t2) * p1 + (t3 - t2) * m1;
        return finish(result);
    }

    JointTransform AnimationClip::sampleTransform(const Target &target, const float time) const {
        JointTransform result = target.rest;
        if (target.translation)
            result.translation = glm::vec3{sample(*target.translation, time)};
        if (target.rotation)
            result.rotation = quatFromXyzw(sample(*target.rotation, time));
        if (target.scale)
            result.scale = glm::vec3{sample(*target.scale, time)};
        return result;
    }
}
