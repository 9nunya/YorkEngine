#ifndef YORK_ENGINE_MOTION_DATABASE_HXX
#define YORK_ENGINE_MOTION_DATABASE_HXX

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace york::engine {
    // Every frame of a retargeted motion-capture set, ready for motion
    // matching: a local pose per frame and a normalized feature vector to
    // search. Built offline (game/projects/human/tools/build_motion_db.py);
    // the engine never retargets or computes features itself.
    //
    // Space: "model space" is the rig's own space with the character's
    // simulation root (the hips projected to the ground, facing the body's
    // heading) at the origin, facing the rig's forward axis. Root velocities
    // and the trajectory features are in that space, so a script works in
    // the MeshPart's local frame.
    //
    // .yorkmotion file, little-endian:
    //   char[8]  "YMOTION1"
    //   u32      version (1)
    //   u32      joints, frames, ranges, features, trajectoryOffset, trajectoryPoints
    //   f32      frameTime (seconds)
    //   joints   x  str name                         (str = u16 length + bytes)
    //   ranges   x  u32 begin, u32 end, str name     (end exclusive)
    //   trajectoryPoints x f32 sample time (seconds ahead)
    //   frames   x  f32[3] hips translation, joints x f32[4] local rotation (xyzw),
    //               f32[3] root velocity, f32 root yaw rate, u8 contact bits (1 = left, 2 = right)
    //   frames   x  features x f32   (already normalized)
    //   features x  f32 offset, then features x f32 scale (raw = normalized * scale + offset)
    //
    // Features at [trajectoryOffset, +4 * trajectoryPoints) are the future
    // trajectory: each point's model-space position (x, z), then each point's
    // facing direction (x, z).
    class MotionDatabase {
    public:
        struct Range {
            uint32_t begin{};
            uint32_t end{};
            std::string name;
        };

        // Throws std::runtime_error for a truncated or malformed file.
        [[nodiscard]] static MotionDatabase parse(std::string_view bytes);

        [[nodiscard]] std::size_t jointCount() const noexcept { return joints_.size(); }
        [[nodiscard]] std::size_t frameCount() const noexcept { return frameCount_; }
        [[nodiscard]] std::size_t featureCount() const noexcept { return featureCount_; }
        [[nodiscard]] float frameTime() const noexcept { return frameTime_; }
        [[nodiscard]] const std::vector<std::string> &jointNames() const noexcept { return joints_; }
        [[nodiscard]] const std::vector<Range> &ranges() const noexcept { return ranges_; }
        [[nodiscard]] uint32_t trajectoryOffset() const noexcept { return trajectoryOffset_; }
        [[nodiscard]] uint32_t trajectoryPoints() const noexcept { return trajectoryPoints_; }
        [[nodiscard]] const std::vector<float> &trajectoryTimes() const noexcept { return trajectoryTimes_; }

        // The range holding `frame`, or nullptr.
        [[nodiscard]] const Range *rangeOf(uint32_t frame) const;

        [[nodiscard]] const glm::vec3 &hipsTranslation(uint32_t frame) const { return hips_.at(frame); }
        [[nodiscard]] const glm::quat &rotation(uint32_t frame, uint32_t joint) const {
            return rotations_.at(static_cast<std::size_t>(frame) * joints_.size() + joint);
        }
        [[nodiscard]] const glm::vec3 &rootVelocity(uint32_t frame) const { return rootVelocity_.at(frame); }
        [[nodiscard]] float rootYawRate(uint32_t frame) const { return rootYawRate_.at(frame); }
        [[nodiscard]] uint8_t contacts(uint32_t frame) const { return contacts_.at(frame); }

        [[nodiscard]] std::span<const float> features(uint32_t frame) const {
            return {features_.data() + static_cast<std::size_t>(frame) * featureCount_, featureCount_};
        }
        [[nodiscard]] const std::vector<float> &featureOffset() const noexcept { return featureOffset_; }
        [[nodiscard]] const std::vector<float> &featureScale() const noexcept { return featureScale_; }

        // Builds a database in memory (tests, procedural sets). Sizes must
        // agree: rotations = frames * joints, features = frames * featureCount.
        struct Data {
            float frameTime{1.0f / 60.0f};
            std::vector<std::string> joints;
            std::vector<Range> ranges;
            uint32_t featureCount{};
            uint32_t trajectoryOffset{};
            uint32_t trajectoryPoints{};
            std::vector<float> trajectoryTimes;
            std::vector<glm::vec3> hips;
            std::vector<glm::quat> rotations;
            std::vector<glm::vec3> rootVelocity;
            std::vector<float> rootYawRate;
            std::vector<uint8_t> contacts;
            std::vector<float> features;
            std::vector<float> featureOffset;
            std::vector<float> featureScale;
        };
        // Throws std::invalid_argument when the sizes disagree.
        explicit MotionDatabase(Data data);

        // Every field, ready to edit and write back through
        // serializeMotionDatabase.
        [[nodiscard]] Data toData() const;

    private:
        std::vector<std::string> joints_;
        std::vector<Range> ranges_;
        std::size_t frameCount_{};
        std::size_t featureCount_{};
        float frameTime_{1.0f / 60.0f};
        uint32_t trajectoryOffset_{};
        uint32_t trajectoryPoints_{};
        std::vector<float> trajectoryTimes_;
        std::vector<glm::vec3> hips_;
        std::vector<glm::quat> rotations_;
        std::vector<glm::vec3> rootVelocity_;
        std::vector<float> rootYawRate_;
        std::vector<uint8_t> contacts_;
        std::vector<float> features_;
        std::vector<float> featureOffset_;
        std::vector<float> featureScale_;
    };

    // The inverse of parse. Throws std::runtime_error for data the runtime
    // constructor would reject (or a name longer than 65535 bytes).
    [[nodiscard]] std::string serializeMotionDatabase(const MotionDatabase::Data &data);
}

#endif // YORK_ENGINE_MOTION_DATABASE_HXX
