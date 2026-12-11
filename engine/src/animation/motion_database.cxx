#include "engine/animation/motion_database.hxx"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace york::engine {
    namespace {
        constexpr std::string_view kMagic = "YMOTION1";
        constexpr uint32_t kVersion = 1;

        void validateData(const MotionDatabase::Data &data) {
            const auto fail = [](const char *what) {
                throw std::invalid_argument(std::string{"motion database: "} + what);
            };
            const std::size_t frameCount = data.hips.size();
            if (!(data.frameTime > 0.0f) || !std::isfinite(data.frameTime)) fail("frame time must be positive");
            if (data.joints.empty()) fail("no joints");
            if (frameCount == 0) fail("no frames");
            if (data.rotations.size() != frameCount * data.joints.size())
                fail("rotation count does not match frames x joints");
            if (data.rootVelocity.size() != frameCount || data.rootYawRate.size() != frameCount ||
                data.contacts.size() != frameCount)
                fail("per-frame root data does not match the frame count");
            if (data.featureCount == 0 || data.features.size() != frameCount * data.featureCount)
                fail("feature count mismatch");
            if (data.featureOffset.size() != data.featureCount || data.featureScale.size() != data.featureCount)
                fail("feature normalization does not match the feature count");
            for (const float scale : data.featureScale)
                if (!(scale > 0.0f) || !std::isfinite(scale)) fail("feature scales must be positive");
            if (data.trajectoryPoints == 0 || data.trajectoryTimes.size() != data.trajectoryPoints ||
                static_cast<std::size_t>(data.trajectoryOffset) + 4u * data.trajectoryPoints > data.featureCount)
                fail("trajectory features do not fit the feature vector");
            if (data.ranges.empty()) fail("no ranges");
            uint32_t previousEnd = 0;
            for (const MotionDatabase::Range &range : data.ranges) {
                if (range.begin >= range.end || range.end > frameCount || range.begin < previousEnd)
                    fail("ranges must be non-empty, ordered, and inside the frames");
                previousEnd = range.end;
            }
            for (const glm::quat &rotation : data.rotations)
                if (!(glm::length(rotation) > 1.0e-6f)) fail("zero rotation");
        }

        class Reader {
        public:
            explicit Reader(std::string_view bytes) : bytes_{bytes} {}

            void need(std::size_t count) const {
                if (count > bytes_.size() - offset_)
                    throw std::runtime_error("motion database is truncated");
            }

            template <typename T>
            T read() {
                need(sizeof(T));
                T value;
                std::memcpy(&value, bytes_.data() + offset_, sizeof(T));
                offset_ += sizeof(T);
                return value;
            }

            float readFloat() {
                const float value = read<float>();
                if (!std::isfinite(value))
                    throw std::runtime_error("motion database has a non-finite value");
                return value;
            }

            std::string readString() {
                const auto length = read<uint16_t>();
                need(length);
                std::string value{bytes_.substr(offset_, length)};
                offset_ += length;
                return value;
            }

            void expect(std::string_view magic) {
                need(magic.size());
                if (bytes_.substr(offset_, magic.size()) != magic)
                    throw std::runtime_error("not a motion database (bad magic)");
                offset_ += magic.size();
            }

            [[nodiscard]] bool done() const noexcept { return offset_ == bytes_.size(); }

        private:
            std::string_view bytes_;
            std::size_t offset_{};
        };

        template <typename T>
        void put(std::string &out, const T &value) {
            out.append(reinterpret_cast<const char *>(&value), sizeof(value));
        }

        void putString(std::string &out, const std::string &value) {
            if (value.size() > 0xFFFFu)
                throw std::runtime_error("motion database name is too long");
            put(out, static_cast<uint16_t>(value.size()));
            out += value;
        }
    }

    MotionDatabase::MotionDatabase(Data data) {
        validateData(data);
        joints_ = std::move(data.joints);
        ranges_ = std::move(data.ranges);
        frameCount_ = data.hips.size();
        featureCount_ = data.featureCount;
        frameTime_ = data.frameTime;
        trajectoryOffset_ = data.trajectoryOffset;
        trajectoryPoints_ = data.trajectoryPoints;
        trajectoryTimes_ = std::move(data.trajectoryTimes);
        hips_ = std::move(data.hips);
        rotations_ = std::move(data.rotations);
        rootVelocity_ = std::move(data.rootVelocity);
        rootYawRate_ = std::move(data.rootYawRate);
        contacts_ = std::move(data.contacts);
        features_ = std::move(data.features);
        featureOffset_ = std::move(data.featureOffset);
        featureScale_ = std::move(data.featureScale);
        for (glm::quat &rotation : rotations_)
            rotation /= glm::length(rotation);
    }

    MotionDatabase::Data MotionDatabase::toData() const {
        Data data;
        data.frameTime = frameTime_;
        data.joints = joints_;
        data.ranges = ranges_;
        data.featureCount = static_cast<uint32_t>(featureCount_);
        data.trajectoryOffset = trajectoryOffset_;
        data.trajectoryPoints = trajectoryPoints_;
        data.trajectoryTimes = trajectoryTimes_;
        data.hips = hips_;
        data.rotations = rotations_;
        data.rootVelocity = rootVelocity_;
        data.rootYawRate = rootYawRate_;
        data.contacts = contacts_;
        data.features = features_;
        data.featureOffset = featureOffset_;
        data.featureScale = featureScale_;
        return data;
    }

    MotionDatabase MotionDatabase::parse(const std::string_view bytes) {
        Reader in{bytes};
        in.expect(kMagic);
        if (in.read<uint32_t>() != kVersion)
            throw std::runtime_error("unsupported motion database version");
        Data data;
        const auto joints = in.read<uint32_t>();
        const auto frames = in.read<uint32_t>();
        const auto ranges = in.read<uint32_t>();
        data.featureCount = in.read<uint32_t>();
        data.trajectoryOffset = in.read<uint32_t>();
        data.trajectoryPoints = in.read<uint32_t>();
        data.frameTime = in.readFloat();
        // Cheap sanity bounds before any allocation sized by the header.
        if (joints == 0 || joints > 1024 || frames == 0 || frames > 50'000'000u || ranges == 0 ||
            ranges > frames || data.featureCount == 0 || data.featureCount > 4096 || data.trajectoryPoints > 64)
            throw std::runtime_error("motion database header is out of range");
        const std::size_t perFrame = (3 + 4 * static_cast<std::size_t>(joints) + 4) * sizeof(float) + 1;
        in.need(static_cast<std::size_t>(frames) * (perFrame + data.featureCount * sizeof(float)));

        data.joints.reserve(joints);
        for (uint32_t i = 0; i < joints; ++i)
            data.joints.push_back(in.readString());
        data.ranges.reserve(ranges);
        for (uint32_t i = 0; i < ranges; ++i) {
            Range range;
            range.begin = in.read<uint32_t>();
            range.end = in.read<uint32_t>();
            range.name = in.readString();
            data.ranges.push_back(std::move(range));
        }
        for (uint32_t i = 0; i < data.trajectoryPoints; ++i)
            data.trajectoryTimes.push_back(in.readFloat());

        data.hips.resize(frames);
        data.rotations.resize(static_cast<std::size_t>(frames) * joints);
        data.rootVelocity.resize(frames);
        data.rootYawRate.resize(frames);
        data.contacts.resize(frames);
        for (uint32_t frame = 0; frame < frames; ++frame) {
            for (int axis = 0; axis < 3; ++axis)
                data.hips[frame][axis] = in.readFloat();
            for (uint32_t joint = 0; joint < joints; ++joint) {
                const float x = in.readFloat(), y = in.readFloat(), z = in.readFloat(), w = in.readFloat();
                data.rotations[static_cast<std::size_t>(frame) * joints + joint] = glm::quat{w, x, y, z};
            }
            for (int axis = 0; axis < 3; ++axis)
                data.rootVelocity[frame][axis] = in.readFloat();
            data.rootYawRate[frame] = in.readFloat();
            data.contacts[frame] = in.read<uint8_t>();
        }
        data.features.resize(static_cast<std::size_t>(frames) * data.featureCount);
        for (float &value : data.features)
            value = in.readFloat();
        data.featureOffset.resize(data.featureCount);
        data.featureScale.resize(data.featureCount);
        for (float &value : data.featureOffset)
            value = in.readFloat();
        for (float &value : data.featureScale)
            value = in.readFloat();
        if (!in.done())
            throw std::runtime_error("motion database has trailing bytes");
        try {
            return MotionDatabase{std::move(data)};
        } catch (const std::invalid_argument &error) {
            throw std::runtime_error(error.what());
        }
    }

    std::string serializeMotionDatabase(const MotionDatabase::Data &data) {
        try {
            validateData(data);
        } catch (const std::invalid_argument &error) {
            throw std::runtime_error(error.what());
        }
        std::string out;
        out.reserve(32 + data.joints.size() * 16 + data.ranges.size() * 24 + data.hips.size() *
                    ((3 + 4 * data.joints.size() + 4) * sizeof(float) + 1 + data.featureCount * sizeof(float)));
        out.append(kMagic);
        put(out, kVersion);
        put(out, static_cast<uint32_t>(data.joints.size()));
        put(out, static_cast<uint32_t>(data.hips.size()));
        put(out, static_cast<uint32_t>(data.ranges.size()));
        put(out, data.featureCount);
        put(out, data.trajectoryOffset);
        put(out, data.trajectoryPoints);
        put(out, data.frameTime);
        for (const std::string &joint : data.joints)
            putString(out, joint);
        for (const MotionDatabase::Range &range : data.ranges) {
            put(out, range.begin);
            put(out, range.end);
            putString(out, range.name);
        }
        for (const float time : data.trajectoryTimes)
            put(out, time);
        for (std::size_t frame = 0; frame < data.hips.size(); ++frame) {
            for (int axis = 0; axis < 3; ++axis)
                put(out, data.hips[frame][axis]);
            for (std::size_t joint = 0; joint < data.joints.size(); ++joint) {
                glm::quat rotation = data.rotations[frame * data.joints.size() + joint];
                rotation /= glm::length(rotation);
                put(out, rotation.x);
                put(out, rotation.y);
                put(out, rotation.z);
                put(out, rotation.w);
            }
            for (int axis = 0; axis < 3; ++axis)
                put(out, data.rootVelocity[frame][axis]);
            put(out, data.rootYawRate[frame]);
            put(out, data.contacts[frame]);
        }
        for (const float value : data.features)
            put(out, value);
        for (const float value : data.featureOffset)
            put(out, value);
        for (const float value : data.featureScale)
            put(out, value);
        return out;
    }

    const MotionDatabase::Range *MotionDatabase::rangeOf(const uint32_t frame) const {
        const auto found = std::upper_bound(ranges_.begin(), ranges_.end(), frame,
                                            [](uint32_t value, const Range &range) { return value < range.end; });
        if (found == ranges_.end() || frame < found->begin)
            return nullptr;
        return &*found;
    }
}
