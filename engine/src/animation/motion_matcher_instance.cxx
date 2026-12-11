#include "engine/animation/motion_matcher_instance.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

#include "engine/animation/skeleton.hxx"
#include "engine/render/mesh_part_instance.hxx"

namespace york::engine {
    namespace {
        float checkedPositive(const float value, const char *what) {
            if (!std::isfinite(value) || value <= 0.0f)
                throw std::invalid_argument(std::string{what} + " must be a positive number");
            return value;
        }
    }

    MotionMatcherInstance::MotionMatcherInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)} {}

    MotionMatcherInstance::~MotionMatcherInstance() = default;

    void MotionMatcherInstance::setDatabase(std::shared_ptr<const MotionDatabase> database, std::string assetId) {
        database_ = std::move(database);
        databaseAsset_ = database_ ? std::move(assetId) : std::string{};
        matcher_ = database_ ? std::make_unique<MotionMatcher>(database_) : nullptr;
        if (matcher_)
            matcher_->settings() = settings_;
        boundMesh_ = nullptr;
        boundSkin_ = nullptr;
        joints_.clear();
    }

    void MotionMatcherInstance::setSearchInterval(const float seconds) {
        settings_.searchInterval = checkedPositive(seconds, "SearchInterval");
        if (matcher_) matcher_->settings().searchInterval = settings_.searchInterval;
    }

    void MotionMatcherInstance::setBlendHalfLife(const float seconds) {
        settings_.blendHalfLife = checkedPositive(seconds, "BlendHalfLife");
        if (matcher_) matcher_->settings().blendHalfLife = settings_.blendHalfLife;
    }

    void MotionMatcherInstance::setPlaybackSpeed(const float speed) {
        if (!std::isfinite(speed) || speed < 0.0f || speed > 4.0f)
            throw std::invalid_argument("PlaybackSpeed must be between 0 and 4");
        playbackSpeed_ = speed;
    }

    void MotionMatcherInstance::setTrajectory(const std::span<const glm::vec3> positions,
                                              const std::span<const glm::vec3> directions) {
        if (!matcher_)
            throw std::logic_error("MotionMatcher has no database; call LoadDatabase first");
        matcher_->setTrajectory(positions, directions);
    }

    std::size_t MotionMatcherInstance::boundJointCount() const noexcept {
        return static_cast<std::size_t>(std::count_if(joints_.begin(), joints_.end(),
                                                      [](const auto &joint) { return joint.has_value(); }));
    }

    void MotionMatcherInstance::bind(MeshPartInstance &mesh) {
        boundMesh_ = &mesh;
        boundSkin_ = mesh.skin().get();
        joints_.assign(database_->jointCount(), std::nullopt);
        for (std::size_t joint = 0; joint < database_->jointCount(); ++joint)
            joints_[joint] = mesh.findJoint(database_->jointNames()[joint]);
    }

    void MotionMatcherInstance::update(const float deltaSeconds) {
        if (!enabled_ || !matcher_)
            return;
        auto *mesh = dynamic_cast<MeshPartInstance *>(parent());
        if (mesh == nullptr || !mesh->skinned())
            return;
        if (mesh != boundMesh_ || mesh->skin().get() != boundSkin_)
            bind(*mesh);
        matcher_->update(deltaSeconds * playbackSpeed_);

        const std::vector<JointTransform> &pose = matcher_->pose();
        const std::size_t meshJoints = mesh->skin()->skeleton->jointCount();
        for (std::size_t joint = 0; joint < joints_.size(); ++joint) {
            if (!joints_[joint] || *joints_[joint] >= meshJoints)
                continue;
            JointTransform local = mesh->jointLocal(*joints_[joint]);
            local.rotation = pose[joint].rotation;
            if (joint == 0)
                local.translation = pose[joint].translation;
            mesh->setJointLocal(*joints_[joint], local);
        }
    }
}
