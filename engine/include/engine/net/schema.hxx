#ifndef YORK_ENGINE_NET_SCHEMA_HXX
#define YORK_ENGINE_NET_SCHEMA_HXX

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "engine/net/bit_stream.hxx"

namespace york::engine::net {
    // A value that can cross the wire. The packet layer and replication speak
    // this, never Luau: the Luau bridge converts at the edge.
    struct NetValue {
        enum class Kind : std::uint8_t { Nil, Bool, Int, Float, String, Vec3, Quat, Color, Instance, List, Struct };
        Kind kind{Kind::Nil};
        bool b{};
        std::int64_t i{};
        double f{};
        std::string s;
        glm::vec3 v{};
        glm::quat q{1, 0, 0, 0};
        std::uint32_t id{};   // Instance: its net id
        std::vector<NetValue> list;
        std::vector<std::pair<std::string, NetValue>> fields;   // Struct, sorted by name

        static NetValue boolean(bool x) { NetValue n; n.kind = Kind::Bool; n.b = x; return n; }
        static NetValue integer(std::int64_t x) { NetValue n; n.kind = Kind::Int; n.i = x; return n; }
        static NetValue number(double x) { NetValue n; n.kind = Kind::Float; n.f = x; return n; }
        static NetValue text(std::string x) { NetValue n; n.kind = Kind::String; n.s = std::move(x); return n; }
        static NetValue vec3(glm::vec3 x) { NetValue n; n.kind = Kind::Vec3; n.v = x; return n; }
        static NetValue quat(glm::quat x) { NetValue n; n.kind = Kind::Quat; n.q = x; return n; }
        static NetValue color(glm::vec3 x) { NetValue n; n.kind = Kind::Color; n.v = x; return n; }
        static NetValue instance(std::uint32_t x) { NetValue n; n.kind = Kind::Instance; n.id = x; return n; }
        [[nodiscard]] const NetValue *field(const std::string &name) const {
            for (const auto &[key, value] : fields) if (key == name) return &value;
            return nullptr;
        }
    };

    // The declared shape of a value: ranges and sizes are part of the type, so
    // both ends know how many bits it takes and the receiver can reject anything
    // outside it. Nothing here is negotiated at runtime; it is all in the schema.
    struct NetType {
        enum class Kind : std::uint8_t { Bool, Int, Float, String, Bytes, Vec3, Quat, Color, Instance, Optional, Array, Struct };
        Kind kind{Kind::Bool};
        std::int64_t min{0}, max{0};          // Int
        double fmin{0}, fmax{0}, step{0.01};  // Float; Vec3 uses +-fmax
        std::uint32_t maxLen{0};              // String / Bytes length, Array count
        std::string className;                // Instance ("" = any)
        std::shared_ptr<const NetType> inner; // Optional / Array
        std::vector<std::pair<std::string, std::shared_ptr<const NetType>>> fields;   // Struct, sorted by name

        // Canonical text of the type, hashed into the schema hash.
        [[nodiscard]] std::string describe() const;
    };

    // Resolves Instance values against what the peer may see. Encoding asks
    // for an id (false: the instance is unknown to / invisible to the peer,
    // which is the sender's bug); decoding asks whether an id is acceptable.
    struct InstanceCodec {
        virtual ~InstanceCodec() = default;
        virtual bool encodeable(std::uint32_t id, const std::string &className) const = 0;
        enum class Decode { Ok, Gone, Invalid };   // Gone: existed but destroyed in flight (drop silently)
        virtual Decode decodeable(std::uint32_t id, const std::string &className) const = 0;
    };

    struct CodecResult { bool ok{true}; bool gone{false}; std::string error; };

    [[nodiscard]] CodecResult encode(const NetType &type, const NetValue &value, BitWriter &out, const InstanceCodec *instances);
    [[nodiscard]] CodecResult decode(const NetType &type, BitReader &in, NetValue &value, const InstanceCodec *instances);

    // Rejects types that are malformed or could decode to something unreasonably large
    // (nested arrays multiply). Empty string = fine.
    [[nodiscard]] std::string validateType(const NetType &type);

    [[nodiscard]] std::uint64_t hashString(const std::string &text);
}

#endif // YORK_ENGINE_NET_SCHEMA_HXX
