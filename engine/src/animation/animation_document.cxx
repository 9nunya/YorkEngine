#include "engine/animation/animation_document.hxx"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "simdjson.h"

namespace york::engine {
    namespace {
        using JsonArray = simdjson::dom::array;
        using JsonElement = simdjson::dom::element;
        using JsonObject = simdjson::dom::object;

        [[noreturn]] void fail(const std::string &message) {
            throw std::runtime_error("animation document: " + message);
        }

        [[nodiscard]] std::size_t valuesPerKey(const types::AnimationInterpolation interpolation) {
            return interpolation == types::AnimationInterpolation::CubicSpline ? 3 : 1;
        }

        [[nodiscard]] std::string_view propertyName(const types::AnimationProperty property) {
            switch (property) {
                case types::AnimationProperty::Translation: return "translation";
                case types::AnimationProperty::Rotation: return "rotation";
                case types::AnimationProperty::Scale: return "scale";
                case types::AnimationProperty::FieldOfView: return "fieldOfView";
            }
            return "translation";
        }

        [[nodiscard]] types::AnimationProperty parseProperty(const std::string_view value) {
            if (value == "translation") return types::AnimationProperty::Translation;
            if (value == "rotation") return types::AnimationProperty::Rotation;
            if (value == "scale") return types::AnimationProperty::Scale;
            if (value == "fieldOfView" || value == "fov") return types::AnimationProperty::FieldOfView;
            fail("unknown channel property '" + std::string{value} + "'");
        }

        [[nodiscard]] std::string_view interpolationName(const types::AnimationInterpolation interpolation) {
            switch (interpolation) {
                case types::AnimationInterpolation::Step: return "step";
                case types::AnimationInterpolation::Linear: return "linear";
                case types::AnimationInterpolation::CubicSpline: return "cubicSpline";
            }
            return "linear";
        }

        [[nodiscard]] types::AnimationInterpolation parseInterpolation(const std::string_view value) {
            if (value == "step") return types::AnimationInterpolation::Step;
            if (value == "linear") return types::AnimationInterpolation::Linear;
            if (value == "cubicSpline" || value == "cubic") return types::AnimationInterpolation::CubicSpline;
            fail("unknown channel interpolation '" + std::string{value} + "'");
        }

        void validate(const types::AnimationClipData &clip) {
            if (!std::isfinite(clip.duration) || clip.duration < 0.0f)
                fail("duration must be a finite, non-negative number");
            float last = 0.0f;
            for (const types::AnimationChannelData &channel : clip.channels) {
                if (channel.target.empty())
                    fail("a channel has no target");
                if (channel.times.empty())
                    fail("channel '" + channel.target + "' has no keys");
                const std::size_t perKey = valuesPerKey(channel.interpolation);
                if (channel.values.size() != channel.times.size() * perKey)
                    fail("channel '" + channel.target + "' has mismatched key and value counts");
                for (std::size_t key = 0; key < channel.times.size(); ++key) {
                    if (!std::isfinite(channel.times[key]) || channel.times[key] < 0.0f)
                        fail("channel '" + channel.target + "' has an invalid key time");
                    if (key > 0 && channel.times[key] < channel.times[key - 1])
                        fail("channel '" + channel.target + "' has key times out of order");
                    last = std::max(last, channel.times[key]);
                }
                for (const glm::vec4 &value : channel.values)
                    if (!std::isfinite(value.x) || !std::isfinite(value.y) ||
                        !std::isfinite(value.z) || !std::isfinite(value.w))
                        fail("channel '" + channel.target + "' has a non-finite value");
            }
            if (clip.duration + 1.0e-4f < last)
                fail("duration ends before its last key");
            for (const types::AnimationRestData &rest : clip.rest) {
                if (rest.target.empty())
                    fail("a rest pose has no target");
                if (!std::isfinite(rest.translation.x) || !std::isfinite(rest.translation.y) ||
                    !std::isfinite(rest.translation.z) || !std::isfinite(rest.rotation.x) ||
                    !std::isfinite(rest.rotation.y) || !std::isfinite(rest.rotation.z) ||
                    !std::isfinite(rest.rotation.w) || !std::isfinite(rest.scale.x) ||
                    !std::isfinite(rest.scale.y) || !std::isfinite(rest.scale.z) ||
                    !std::isfinite(rest.parentRotation.x) || !std::isfinite(rest.parentRotation.y) ||
                    !std::isfinite(rest.parentRotation.z) || !std::isfinite(rest.parentRotation.w))
                    fail("rest pose '" + rest.target + "' has a non-finite value");
            }
        }

        [[nodiscard]] std::string escape(const std::string_view text) {
            std::string result;
            result.reserve(text.size() + 8);
            for (const char character : text) {
                const auto byte = static_cast<unsigned char>(character);
                switch (character) {
                    case '"': result += "\\\""; break;
                    case '\\': result += "\\\\"; break;
                    case '\b': result += "\\b"; break;
                    case '\f': result += "\\f"; break;
                    case '\n': result += "\\n"; break;
                    case '\r': result += "\\r"; break;
                    case '\t': result += "\\t"; break;
                    default:
                        if (byte < 0x20) {
                            static constexpr char digits[] = "0123456789abcdef";
                            result += "\\u00";
                            result += digits[byte >> 4];
                            result += digits[byte & 0x0f];
                        } else {
                            result += character;
                        }
                }
            }
            return result;
        }

        void writeVec4(std::ostringstream &out, const glm::vec4 &value) {
            out << '[' << value.x << ',' << value.y << ',' << value.z << ',' << value.w << ']';
        }

        void writeVec3(std::ostringstream &out, const glm::vec3 &value) {
            out << '[' << value.x << ',' << value.y << ',' << value.z << ']';
        }

        void writeQuat(std::ostringstream &out, const glm::quat &value) {
            out << '[' << value.x << ',' << value.y << ',' << value.z << ',' << value.w << ']';
        }

        template <typename T>
        [[nodiscard]] T required(const JsonObject &object, const char *key) {
            T value{};
            if (object[key].get(value) != simdjson::SUCCESS)
                fail(std::string{"missing or invalid '"} + key + "'");
            return value;
        }

        [[nodiscard]] glm::vec4 readVec4(const JsonElement &element, const std::string &what) {
            JsonArray array;
            if (element.get(array) != simdjson::SUCCESS)
                fail(what + " must be an array of four numbers");
            std::array<double, 4> values{};
            std::size_t count = 0;
            for (const JsonElement entry : array) {
                if (count >= values.size())
                    fail(what + " has too many components");
                if (entry.get(values[count]) != simdjson::SUCCESS)
                    fail(what + " has a non-numeric component");
                ++count;
            }
            if (count != values.size())
                fail(what + " must have four components");
            for (const double value : values)
                if (!std::isfinite(value))
                    fail(what + " has a non-finite component");
            return {static_cast<float>(values[0]), static_cast<float>(values[1]),
                    static_cast<float>(values[2]), static_cast<float>(values[3])};
        }

        [[nodiscard]] glm::vec3 readVec3(const JsonElement &element, const std::string &what) {
            JsonArray array;
            if (element.get(array) != simdjson::SUCCESS)
                fail(what + " must be an array of three numbers");
            std::array<double, 3> values{};
            std::size_t count = 0;
            for (const JsonElement entry : array) {
                if (count >= values.size())
                    fail(what + " has too many components");
                if (entry.get(values[count]) != simdjson::SUCCESS)
                    fail(what + " has a non-numeric component");
                ++count;
            }
            if (count != values.size())
                fail(what + " must have three components");
            for (const double value : values)
                if (!std::isfinite(value))
                    fail(what + " has a non-finite component");
            return {static_cast<float>(values[0]), static_cast<float>(values[1]),
                    static_cast<float>(values[2])};
        }

        [[nodiscard]] glm::quat readQuat(const JsonElement &element, const std::string &what) {
            const glm::vec4 value = readVec4(element, what);
            const glm::quat rotation{value.w, value.x, value.y, value.z};
            if (glm::length(rotation) < 1.0e-6f)
                fail(what + " is a zero rotation");
            return glm::normalize(rotation);
        }
    }

    bool isAnimationDocumentPath(const std::string_view path) {
        if (path.size() < kAnimationDocumentExtension.size())
            return false;
        const std::string_view tail = path.substr(path.size() - kAnimationDocumentExtension.size());
        for (std::size_t i = 0; i < tail.size(); ++i) {
            char character = tail[i];
            if (character >= 'A' && character <= 'Z')
                character = static_cast<char>(character - 'A' + 'a');
            if (character != kAnimationDocumentExtension[i])
                return false;
        }
        return true;
    }

    types::AnimationClipData parseAnimationDocument(const std::string_view json) {
        try {
            simdjson::dom::parser parser;
            JsonElement root;
            if (parser.parse(json).get(root) != simdjson::SUCCESS)
                fail("invalid JSON");
            JsonObject object;
            if (root.get(object) != simdjson::SUCCESS)
                fail("root must be an object");

            const std::uint64_t version = required<std::uint64_t>(object, "schemaVersion");
            if (version != 1)
                fail("unsupported schema version " + std::to_string(version));

            types::AnimationClipData clip;
            const std::string_view name = required<std::string_view>(object, "name");
            clip.name = name;
            const double duration = required<double>(object, "duration");
            if (!std::isfinite(duration) || duration < 0.0)
                fail("duration must be a finite, non-negative number");
            clip.duration = static_cast<float>(duration);

            const JsonArray channels = required<JsonArray>(object, "channels");
            for (const JsonElement channelElement : channels) {
                JsonObject channelObject;
                if (channelElement.get(channelObject) != simdjson::SUCCESS)
                    fail("a channel must be an object");
                types::AnimationChannelData channel;
                const std::string_view target = required<std::string_view>(channelObject, "target");
                channel.target = target;
                const std::string_view property = required<std::string_view>(channelObject, "property");
                channel.property = parseProperty(property);
                const std::string_view interpolation =
                    required<std::string_view>(channelObject, "interpolation");
                channel.interpolation = parseInterpolation(interpolation);

                const JsonArray times = required<JsonArray>(channelObject, "times");
                for (const JsonElement timeElement : times) {
                    double time = 0.0;
                    if (timeElement.get(time) != simdjson::SUCCESS)
                        fail("channel '" + channel.target + "' has a non-numeric key time");
                    if (!std::isfinite(time) || time < 0.0)
                        fail("channel '" + channel.target + "' has an invalid key time");
                    channel.times.push_back(static_cast<float>(time));
                }

                const JsonArray values = required<JsonArray>(channelObject, "values");
                std::size_t valueCount = 0;
                for (const JsonElement valueElement : values) {
                    channel.values.push_back(
                        readVec4(valueElement, "channel '" + channel.target + "' value"));
                    ++valueCount;
                }
                if (channel.times.empty())
                    fail("channel '" + channel.target + "' has no keys");
                if (valueCount != channel.times.size() * valuesPerKey(channel.interpolation))
                    fail("channel '" + channel.target + "' has mismatched key and value counts");
                clip.channels.push_back(std::move(channel));
            }

            const JsonArray rest = required<JsonArray>(object, "rest");
            for (const JsonElement restElement : rest) {
                JsonObject restObject;
                if (restElement.get(restObject) != simdjson::SUCCESS)
                    fail("a rest pose must be an object");
                types::AnimationRestData entry;
                const std::string_view target = required<std::string_view>(restObject, "target");
                entry.target = target;
                entry.translation = readVec3(restObject["translation"], "rest translation");
                entry.rotation = readQuat(restObject["rotation"], "rest rotation");
                entry.scale = readVec3(restObject["scale"], "rest scale");
                entry.parentRotation = readQuat(restObject["parentRotation"], "rest parent rotation");
                clip.rest.push_back(std::move(entry));
            }

            validate(clip);
            return clip;
        } catch (const simdjson::simdjson_error &error) {
            fail(std::string{"invalid JSON: "} + error.what());
        }
    }

    std::string serializeAnimationDocument(const types::AnimationClipData &clip) {
        validate(clip);
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::setprecision(9);
        out << "{\n";
        out << "  \"schemaVersion\": 1,\n";
        out << "  \"name\": \"" << escape(clip.name) << "\",\n";
        out << "  \"duration\": " << clip.duration << ",\n";
        out << "  \"channels\": [";
        for (std::size_t channelIndex = 0; channelIndex < clip.channels.size(); ++channelIndex) {
            const types::AnimationChannelData &channel = clip.channels[channelIndex];
            if (channelIndex > 0)
                out << ',';
            out << "\n    {\n";
            out << "      \"target\": \"" << escape(channel.target) << "\",\n";
            out << "      \"property\": \"" << propertyName(channel.property) << "\",\n";
            out << "      \"interpolation\": \"" << interpolationName(channel.interpolation) << "\",\n";
            out << "      \"times\": [";
            for (std::size_t key = 0; key < channel.times.size(); ++key) {
                if (key > 0) out << ',';
                out << channel.times[key];
            }
            out << "],\n";
            out << "      \"values\": [";
            const std::size_t perKey = valuesPerKey(channel.interpolation);
            for (std::size_t key = 0; key < channel.times.size(); ++key) {
                if (key > 0) out << ',';
                if (perKey > 1) out << '[';
                for (std::size_t slot = 0; slot < perKey; ++slot) {
                    if (slot > 0) out << ',';
                    writeVec4(out, channel.values[key * perKey + slot]);
                }
                if (perKey > 1) out << ']';
            }
            out << "]\n    }";
        }
        if (!clip.channels.empty())
            out << '\n';
        out << "  ],\n";
        out << "  \"rest\": [";
        for (std::size_t restIndex = 0; restIndex < clip.rest.size(); ++restIndex) {
            const types::AnimationRestData &rest = clip.rest[restIndex];
            if (restIndex > 0)
                out << ',';
            out << "\n    {\n";
            out << "      \"target\": \"" << escape(rest.target) << "\",\n";
            out << "      \"translation\": ";
            writeVec3(out, rest.translation);
            out << ",\n      \"rotation\": ";
            writeQuat(out, rest.rotation);
            out << ",\n      \"scale\": ";
            writeVec3(out, rest.scale);
            out << ",\n      \"parentRotation\": ";
            writeQuat(out, rest.parentRotation);
            out << "\n    }";
        }
        if (!clip.rest.empty())
            out << '\n';
        out << "  ]\n";
        out << "}\n";
        return out.str();
    }
}
