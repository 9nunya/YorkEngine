#include "engine/animation/motion_matcher.hxx"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace york::engine {
    namespace {
        constexpr float kLn2 = 0.69314718056f;

        // Rotation vector (axis * angle) of the shortest rotation q stands for.
        [[nodiscard]] glm::vec3 logRotation(glm::quat q) {
            if (q.w < 0.0f)
                q = -q;
            const glm::vec3 v{q.x, q.y, q.z};
            const float length = glm::length(v);
            if (length < 1.0e-8f)
                return v * 2.0f;
            return v * (2.0f * std::atan2(length, q.w) / length);
        }

        [[nodiscard]] glm::quat expRotation(const glm::vec3 &r) {
            const float angle = glm::length(r);
            if (angle < 1.0e-8f)
                return glm::normalize(glm::quat{1.0f, r.x * 0.5f, r.y * 0.5f, r.z * 0.5f});
            const glm::vec3 axis = r / angle;
            const float s = std::sin(angle * 0.5f);
            return glm::quat{std::cos(angle * 0.5f), axis.x * s, axis.y * s, axis.z * s};
        }

        // Critically damped spring decaying (x, v) to zero, exact for any dt.
        void decay(glm::vec3 &x, glm::vec3 &v, const float halfLife, const float dt) {
            const float y = 2.0f * kLn2 / std::max(halfLife, 1.0e-4f);
            const glm::vec3 j1 = v + x * y;
            const float e = std::exp(-y * dt);
            x = e * (x + j1 * dt);
            v = e * (v - j1 * y * dt);
        }
    }

    MotionMatcher::MotionMatcher(std::shared_ptr<const MotionDatabase> database) : database_{std::move(database)} {
        if (!database_)
            throw std::invalid_argument("motion matcher needs a database");
        const std::size_t joints = database_->jointCount();
        const uint32_t points = database_->trajectoryPoints();
        query_.resize(database_->featureCount());
        trajectoryPosition_.assign(points, glm::vec2{0.0f});
        trajectoryDirection_.assign(points, glm::vec2{0.0f, 1.0f});
        offsetRotation_.assign(joints, glm::vec3{0.0f});
        offsetAngular_.assign(joints, glm::vec3{0.0f});
        destination_.resize(joints);
        scratchAngular_.resize(joints);
        pose_.resize(joints);
        previousPose_.resize(joints);
    }

    void MotionMatcher::setTrajectory(const std::span<const glm::vec3> positions,
                                      const std::span<const glm::vec3> directions) {
        const std::size_t points = trajectoryPosition_.size();
        for (std::size_t i = 0; i < std::min(points, positions.size()); ++i) {
            const glm::vec3 &p = positions[i];
            if (std::isfinite(p.x) && std::isfinite(p.z))
                trajectoryPosition_[i] = {p.x, p.z};
        }
        for (std::size_t i = 0; i < std::min(points, directions.size()); ++i) {
            const glm::vec2 d{directions[i].x, directions[i].z};
            const float length = glm::length(d);
            if (std::isfinite(length) && length > 1.0e-6f)
                trajectoryDirection_[i] = d / length;
        }
        hasTrajectory_ = true;
    }

    void MotionMatcher::reset(const uint32_t frame) {
        const MotionDatabase &db = *database_;
        lockedRange_ = nullptr;
        rangeFinished_ = false;
        const auto *range = db.rangeOf(std::min<uint32_t>(frame, static_cast<uint32_t>(db.frameCount() - 1)));
        cursor_ = range ? static_cast<double>(std::min(frame, range->end - 1)) : 0.0;
        std::fill(offsetRotation_.begin(), offsetRotation_.end(), glm::vec3{0.0f});
        std::fill(offsetAngular_.begin(), offsetAngular_.end(), glm::vec3{0.0f});
        offsetHips_ = offsetHipsVelocity_ = glm::vec3{0.0f};
        sinceSearch_ = 0.0f;
        forceSearch_ = false;
        started_ = true;
        sample(cursor_, destinationHips_, destination_);
        writePose();
        previousPose_ = pose_;
    }

    const std::string &MotionMatcher::rangeName() const {
        static const std::string none;
        const auto *range = database_->rangeOf(frame());
        return range ? range->name : none;
    }

    bool MotionMatcher::rangeAllowed(const MotionDatabase::Range &range) const {
        const std::string &tag = settings_.rangeTag;
        if (tag.empty())
            return true;
        // "loco/Neutral_ID*": a raw name prefix, so one tag can cover several
        // takes of a family (an idle and its mirror) without a '/' boundary.
        if (tag.back() == '*')
            return range.name.compare(0, tag.size() - 1, tag, 0, tag.size() - 1) == 0;
        if (range.name == tag)
            return true;
        return range.name.size() > tag.size() && range.name.compare(0, tag.size(), tag) == 0 &&
               range.name[tag.size()] == '/';
    }

    void MotionMatcher::setRangeTag(std::string tag) {
        settings_.rangeTag = std::move(tag);
        if (lockedRange_ && !rangeAllowed(*lockedRange_)) {
            lockedRange_ = nullptr;
            rangeFinished_ = false;
        }
        forceSearch_ = true;
    }

    void MotionMatcher::playRange(const std::string_view name, const uint32_t startFrame, const bool blend) {
        auto found = std::find_if(database_->ranges().begin(), database_->ranges().end(),
                                  [&](const MotionDatabase::Range &range) { return range.name == name; });
        // Lua callers often know only the behavior family ("action/fall"), not
        // the generated take number. A unique prefix is accepted as well.
        if (found == database_->ranges().end())
            found = std::find_if(database_->ranges().begin(), database_->ranges().end(),
                                 [&](const MotionDatabase::Range &range) { return range.name.rfind(name, 0) == 0; });
        if (found == database_->ranges().end())
            throw std::invalid_argument("motion database has no range '" + std::string{name} + "'");
        const bool started = started_;
        lockedRange_ = &*found;
        rangeFinished_ = false;
        started_ = true;
        hasTrajectory_ = false;
        sinceSearch_ = 0.0f;
        forceSearch_ = false;
        const uint32_t last = lockedRange_->end - 1;
        const bool inertialize = blend && started && pose_.size() == previousPose_.size() && !pose_.empty();
        cursor_ = static_cast<double>(std::min(lockedRange_->begin + startFrame, last));
        if (inertialize) {
            // Same as a search transition: the pose last written (and its
            // velocity) is the source, the offsets make the output equal it
            // now and decay toward the new range over blendHalfLife.
            const float inverseDelta = 1.0f / std::max(lastDelta_, 1e-4f);
            glm::vec3 destinationHipsVelocity{0.0f};
            const auto frame = static_cast<uint32_t>(cursor_);
            sample(cursor_, destinationHips_, destination_);
            sampleVelocity(frame, destinationHipsVelocity, scratchAngular_);
            for (std::size_t joint = 0; joint < pose_.size(); ++joint) {
                const glm::quat &source = pose_[joint].rotation;
                const glm::vec3 sourceAngular =
                    logRotation(source * glm::inverse(previousPose_[joint].rotation)) * inverseDelta;
                offsetRotation_[joint] = logRotation(source * glm::inverse(destination_[joint]));
                offsetAngular_[joint] = sourceAngular - scratchAngular_[joint];
            }
            const glm::vec3 sourceHips = pose_[0].translation;
            offsetHips_ = sourceHips - destinationHips_;
            offsetHipsVelocity_ = (sourceHips - previousPose_[0].translation) * inverseDelta - destinationHipsVelocity;
            writePose();
            return;
        }
        std::fill(offsetRotation_.begin(), offsetRotation_.end(), glm::vec3{0.0f});
        std::fill(offsetAngular_.begin(), offsetAngular_.end(), glm::vec3{0.0f});
        offsetHips_ = offsetHipsVelocity_ = glm::vec3{0.0f};
        sample(cursor_, destinationHips_, destination_);
        writePose();
        previousPose_ = pose_;
    }

    void MotionMatcher::clearRangeLock() noexcept {
        if (!lockedRange_)
            return;
        lockedRange_ = nullptr;
        rangeFinished_ = false;
        forceSearch_ = true;
    }

    const std::string *MotionMatcher::findRange(const std::string_view prefix) const {
        for (const MotionDatabase::Range &range : database_->ranges())
            if (range.name.rfind(prefix, 0) == 0)
                return &range.name;
        return nullptr;
    }

    glm::vec3 MotionMatcher::rootVelocity() const { return database_->rootVelocity(frame()); }
    float MotionMatcher::rootYawRate() const { return database_->rootYawRate(frame()); }
    uint8_t MotionMatcher::contacts() const { return database_->contacts(frame()); }

    void MotionMatcher::sample(const double cursor, glm::vec3 &hips, std::vector<glm::quat> &rotations) const {
        const MotionDatabase &db = *database_;
        const auto base = static_cast<uint32_t>(std::floor(cursor));
        const auto *range = db.rangeOf(base);
        const uint32_t next = range && base + 1 < range->end ? base + 1 : base;
        const float t = static_cast<float>(cursor - std::floor(cursor));
        hips = glm::mix(db.hipsTranslation(base), db.hipsTranslation(next), t);
        for (uint32_t joint = 0; joint < db.jointCount(); ++joint)
            rotations[joint] = glm::slerp(db.rotation(base, joint), db.rotation(next, joint), t);
    }

    void MotionMatcher::sampleVelocity(const uint32_t frame, glm::vec3 &hips, std::vector<glm::vec3> &angular) const {
        const MotionDatabase &db = *database_;
        const auto *range = db.rangeOf(frame);
        // Forward difference, backward at the last frame of a range.
        uint32_t a = frame, b = frame + 1;
        if (!range || b >= range->end) {
            b = frame;
            a = range && frame > range->begin ? frame - 1 : frame;
        }
        if (a == b) {
            hips = glm::vec3{0.0f};
            std::fill(angular.begin(), angular.end(), glm::vec3{0.0f});
            return;
        }
        const float inverse = 1.0f / db.frameTime();
        hips = (db.hipsTranslation(b) - db.hipsTranslation(a)) * inverse;
        for (uint32_t joint = 0; joint < db.jointCount(); ++joint)
            angular[joint] = logRotation(db.rotation(b, joint) * glm::inverse(db.rotation(a, joint))) * inverse;
    }

    void MotionMatcher::writePose() {
        for (std::size_t joint = 0; joint < pose_.size(); ++joint) {
            pose_[joint].rotation = glm::normalize(expRotation(offsetRotation_[joint]) * destination_[joint]);
            pose_[joint].translation = glm::vec3{0.0f};
            pose_[joint].scale = glm::vec3{1.0f};
        }
        // Joint 0 carries the hips translation; the file stores hips first.
        pose_[0].translation = destinationHips_ + offsetHips_;
    }

    void MotionMatcher::buildQuery(const uint32_t current) {
        const MotionDatabase &db = *database_;
        const std::span<const float> features = db.features(current);
        std::copy(features.begin(), features.end(), query_.begin());
        if (!hasTrajectory_)
            return;
        const auto &offset = db.featureOffset();
        const auto &scale = db.featureScale();
        const uint32_t base = db.trajectoryOffset();
        const uint32_t points = db.trajectoryPoints();
        const auto put = [&](const uint32_t index, const float raw) {
            query_[index] = (raw - offset[index]) / scale[index];
        };
        for (uint32_t p = 0; p < points; ++p) {
            put(base + 2 * p, trajectoryPosition_[p].x);
            put(base + 2 * p + 1, trajectoryPosition_[p].y);
            put(base + 2 * points + 2 * p, trajectoryDirection_[p].x);
            put(base + 2 * points + 2 * p + 1, trajectoryDirection_[p].y);
        }
    }

    uint32_t MotionMatcher::search(const std::span<const float> query, const uint32_t current, float &cost) const {
        const MotionDatabase &db = *database_;
        const std::size_t count = db.featureCount();
        const auto *currentRange = started_ ? db.rangeOf(current) : nullptr;
        float best = std::numeric_limits<float>::max();
        uint32_t bestFrame = current;
        for (const MotionDatabase::Range &range : db.ranges()) {
            if (!rangeAllowed(range))
                continue;
            const uint32_t end = range.end - std::min(settings_.endMargin, range.end - range.begin - 1);
            for (uint32_t frame = range.begin; frame < end; ++frame) {
                if (currentRange == &range) {
                    const uint32_t gap = frame > current ? frame - current : current - frame;
                    if (gap < settings_.ignoreNearby)
                        continue;
                }
                const float *f = db.features(frame).data();
                float sum = 0.0f;
                // Early out: most frames lose within the first few features.
                for (std::size_t i = 0; i < count && sum < best; ++i) {
                    const float d = query[i] - f[i];
                    sum += d * d;
                }
                if (sum < best) {
                    best = sum;
                    bestFrame = frame;
                }
            }
        }
        cost = best;
        return bestFrame;
    }

    void MotionMatcher::update(float deltaSeconds) {
        if (!std::isfinite(deltaSeconds) || deltaSeconds <= 0.0f)
            return;
        deltaSeconds = std::min(deltaSeconds, 0.25f);
        lastDelta_ = deltaSeconds;
        const MotionDatabase &db = *database_;
        if (lockedRange_) {
            previousPose_ = pose_;
            if (!rangeFinished_)
                cursor_ += static_cast<double>(deltaSeconds / db.frameTime());
            if (cursor_ >= static_cast<double>(lockedRange_->end - 1)) {
                cursor_ = static_cast<double>(lockedRange_->end - 1);
                rangeFinished_ = true;
            }
            for (std::size_t joint = 0; joint < offsetRotation_.size(); ++joint)
                decay(offsetRotation_[joint], offsetAngular_[joint], settings_.blendHalfLife, deltaSeconds);
            decay(offsetHips_, offsetHipsVelocity_, settings_.blendHalfLife, deltaSeconds);
            sample(cursor_, destinationHips_, destination_);
            writePose();
            return;
        }
        if (!started_) {
            // First update: pick the best start for the trajectory, no blend.
            buildQuery(0);
            float cost = 0.0f;
            const uint32_t first = search(query_, 0, cost);
            lastCost_ = cost;
            ++searches_;
            reset(first);
            return;
        }

        previousPose_ = pose_;

        // Play on; the end of a range forces a jump. The range is the one the
        // cursor was in before advancing: ranges are contiguous, so a long
        // frame (low frame rate, or play resuming at the last frame of a
        // released lock) would otherwise step straight into the next take
        // segment and keep playing it. A range the tag no longer allows is
        // left at once rather than played out.
        const auto *range = db.rangeOf(frame());
        cursor_ += static_cast<double>(deltaSeconds / db.frameTime());
        bool mustJump = range != nullptr && !rangeAllowed(*range);
        if (!range || cursor_ >= static_cast<double>(range->end - 1)) {
            const uint32_t last = range ? range->end - 1 : static_cast<uint32_t>(db.frameCount() - 1);
            cursor_ = static_cast<double>(last);
            mustJump = true;
        } else if (cursor_ >= static_cast<double>(range->end - std::min(settings_.endMargin, range->end - range->begin - 1))) {
            mustJump = true;
        }

        for (std::size_t joint = 0; joint < offsetRotation_.size(); ++joint)
            decay(offsetRotation_[joint], offsetAngular_[joint], settings_.blendHalfLife, deltaSeconds);
        decay(offsetHips_, offsetHipsVelocity_, settings_.blendHalfLife, deltaSeconds);
        sample(cursor_, destinationHips_, destination_);
        writePose();

        sinceSearch_ += deltaSeconds;
        if (!(mustJump || forceSearch_ || sinceSearch_ >= settings_.searchInterval))
            return;
        sinceSearch_ = 0.0f;
        forceSearch_ = false;

        const uint32_t current = frame();
        buildQuery(current);
        float cost = 0.0f;
        const uint32_t best = search(query_, current, cost);
        ++searches_;
        lastCost_ = cost;
        if (!mustJump) {
            float continuing = 0.0f;
            const float *f = db.features(current).data();
            for (std::size_t i = 0; i < query_.size(); ++i) {
                const float d = query_[i] - f[i];
                continuing += d * d;
            }
            if (cost >= continuing - settings_.switchMargin)
                return;
        }
        if (best == current)
            return;

        // Inertialize: the pose just written (and its velocity) is the
        // source; the offset makes this frame's output equal it exactly.
        const float inverseDelta = 1.0f / deltaSeconds;
        glm::vec3 destinationHipsVelocity{0.0f};
        cursor_ = static_cast<double>(best);
        sample(cursor_, destinationHips_, destination_);
        sampleVelocity(best, destinationHipsVelocity, scratchAngular_);
        for (std::size_t joint = 0; joint < pose_.size(); ++joint) {
            const glm::quat &source = pose_[joint].rotation;
            const glm::vec3 sourceAngular =
                logRotation(source * glm::inverse(previousPose_[joint].rotation)) * inverseDelta;
            offsetRotation_[joint] = logRotation(source * glm::inverse(destination_[joint]));
            offsetAngular_[joint] = sourceAngular - scratchAngular_[joint];
        }
        const glm::vec3 sourceHips = pose_[0].translation;
        const glm::vec3 sourceHipsVelocity = (sourceHips - previousPose_[0].translation) * inverseDelta;
        offsetHips_ = sourceHips - destinationHips_;
        offsetHipsVelocity_ = sourceHipsVelocity - destinationHipsVelocity;
        writePose();
        ++transitions_;
    }
}
