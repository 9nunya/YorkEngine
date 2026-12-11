#include "engine/net/schema.hxx"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace york::engine::net {
    namespace {
        constexpr unsigned kInstanceBits = 24;
        constexpr double kInvSqrt2 = 0.70710678118654752;
        constexpr std::uint64_t kMaxElements = 4096;
        constexpr int kMaxDepth = 8;

        CodecResult fail(std::string why) { return {false, false, std::move(why)}; }

        unsigned stepBits(const double lo, const double hi, const double step) {
            return bitsFor(static_cast<std::uint64_t>(std::llround((hi - lo) / step)));
        }
        std::uint64_t stepCount(const double lo, const double hi, const double step) {
            return static_cast<std::uint64_t>(std::llround((hi - lo) / step));
        }

        CodecResult putFloat(const double v, const double lo, const double hi, const double step, BitWriter &out) {
            if (!std::isfinite(v) || v < lo || v > hi) return fail("number out of range");
            out.write(static_cast<std::uint64_t>(std::llround((v - lo) / step)), stepBits(lo, hi, step));
            return {};
        }
        CodecResult getFloat(BitReader &in, const double lo, const double hi, const double step, double &v) {
            const std::uint64_t q = in.read(stepBits(lo, hi, step));
            if (!in.ok()) return fail("truncated");
            if (q > stepCount(lo, hi, step)) return fail("number out of range");
            v = std::min(lo + static_cast<double>(q) * step, hi);
            return {};
        }

        // Text may carry newlines and tabs but no other control characters, and must be UTF-8,
        // so a peer cannot smuggle terminal escapes or broken encodings into logs and UI.
        bool validText(const std::string &s) {
            for (std::size_t i = 0; i < s.size();) {
                const auto c = static_cast<unsigned char>(s[i]);
                if (c < 0x20 && c != '\n' && c != '\t') return false;
                if (c == 0x7F) return false;
                std::size_t extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 99;
                if (extra == 99) return false;
                for (std::size_t k = 1; k <= extra; ++k)
                    if (i + k >= s.size() || (static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
                i += extra + 1;
            }
            return true;
        }

        std::uint64_t worstElements(const NetType &t, std::uint64_t multiplier, int depth, std::string &why) {
            if (depth > kMaxDepth) { why = "type nests too deeply"; return 0; }
            std::uint64_t total = 1;
            switch (t.kind) {
                case NetType::Kind::Optional: total += worstElements(*t.inner, multiplier, depth + 1, why); break;
                case NetType::Kind::Array: {
                    const std::uint64_t inner = worstElements(*t.inner, multiplier * std::max<std::uint32_t>(t.maxLen, 1), depth + 1, why);
                    total += static_cast<std::uint64_t>(t.maxLen) * inner;
                    break;
                }
                case NetType::Kind::Struct:
                    for (const auto &[name, field] : t.fields) total += worstElements(*field, multiplier, depth + 1, why);
                    break;
                default: break;
            }
            if (total * multiplier > kMaxElements) why = "type could decode to more than 4096 values";
            return total;
        }
    }

    std::string NetType::describe() const {
        std::ostringstream o;
        switch (kind) {
            case Kind::Bool: o << "b"; break;
            case Kind::Int: o << "i" << min << ":" << max; break;
            case Kind::Float: o << "f" << fmin << ":" << fmax << ":" << step; break;
            case Kind::String: o << "s" << maxLen; break;
            case Kind::Bytes: o << "y" << maxLen; break;
            case Kind::Vec3: o << "v" << fmax << ":" << step; break;
            case Kind::Quat: o << "q"; break;
            case Kind::Color: o << "c"; break;
            case Kind::Instance: o << "I" << className; break;
            case Kind::Optional: o << "?(" << inner->describe() << ")"; break;
            case Kind::Array: o << "[" << maxLen << "](" << inner->describe() << ")"; break;
            case Kind::Struct:
                o << "{";
                for (const auto &[name, field] : fields) o << name << "=" << field->describe() << ",";
                o << "}";
                break;
        }
        return o.str();
    }

    std::string validateType(const NetType &type) {
        std::string why;
        (void) worstElements(type, 1, 0, why);
        return why;
    }

    std::uint64_t hashString(const std::string &text) {
        std::uint64_t h = 1469598103934665603ull;
        for (const unsigned char c : text) { h ^= c; h *= 1099511628211ull; }
        return h;
    }

    CodecResult encode(const NetType &type, const NetValue &value, BitWriter &out, const InstanceCodec *instances) {
        using K = NetType::Kind;
        using V = NetValue::Kind;
        switch (type.kind) {
            case K::Bool:
                if (value.kind != V::Bool) return fail("expected a boolean");
                out.write(value.b ? 1 : 0, 1);
                return {};
            case K::Int: {
                if (value.kind != V::Int) return fail("expected an integer");
                if (value.i < type.min || value.i > type.max) return fail("integer out of range");
                out.write(static_cast<std::uint64_t>(value.i - type.min), bitsFor(static_cast<std::uint64_t>(type.max - type.min)));
                return {};
            }
            case K::Float:
                if (value.kind != V::Float && value.kind != V::Int) return fail("expected a number");
                return putFloat(value.kind == V::Int ? static_cast<double>(value.i) : value.f, type.fmin, type.fmax, type.step, out);
            case K::String:
            case K::Bytes: {
                if (value.kind != V::String) return fail("expected a string");
                if (value.s.size() > type.maxLen) return fail("string too long");
                if (type.kind == K::String && !validText(value.s)) return fail("string has invalid or control characters");
                out.write(value.s.size(), bitsFor(type.maxLen));
                for (const unsigned char c : value.s) out.write(c, 8);
                return {};
            }
            case K::Vec3: {
                if (value.kind != V::Vec3) return fail("expected a Vector3");
                for (const float c : {value.v.x, value.v.y, value.v.z})
                    if (auto r = putFloat(c, -type.fmax, type.fmax, type.step, out); !r.ok) return r;
                return {};
            }
            case K::Color: {
                if (value.kind != V::Color) return fail("expected a Color3");
                for (const float c : {value.v.x, value.v.y, value.v.z}) {
                    if (!std::isfinite(c)) return fail("bad color");
                    out.write(static_cast<std::uint64_t>(std::lround(std::clamp(c, 0.0f, 1.0f) * 255.0f)), 8);
                }
                return {};
            }
            case K::Quat: {
                if (value.kind != V::Quat) return fail("expected a Quaternion");
                glm::quat q = value.q;
                const float length = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
                if (!std::isfinite(length) || length < 1e-6f) return fail("bad quaternion");
                q = glm::quat{q.w / length, q.x / length, q.y / length, q.z / length};
                const float c[4] = {q.x, q.y, q.z, q.w};
                int largest = 0;
                for (int i = 1; i < 4; ++i) if (std::fabs(c[i]) > std::fabs(c[largest])) largest = i;
                const float sign = c[largest] < 0 ? -1.0f : 1.0f;
                out.write(static_cast<std::uint64_t>(largest), 2);
                for (int i = 0; i < 4; ++i) {
                    if (i == largest) continue;
                    const double n = std::clamp(static_cast<double>(c[i] * sign) / kInvSqrt2, -1.0, 1.0);
                    out.write(static_cast<std::uint64_t>(std::llround((n * 0.5 + 0.5) * 1023.0)), 10);
                }
                return {};
            }
            case K::Instance: {
                if (value.kind != V::Instance) return fail("expected an Instance");
                if (value.id >= (1u << kInstanceBits)) return fail("bad instance id");
                if (instances == nullptr || !instances->encodeable(value.id, type.className))
                    return fail("instance is not known to the receiver (or is not a " + (type.className.empty() ? std::string{"valid instance"} : type.className) + ")");
                out.write(value.id, kInstanceBits);
                return {};
            }
            case K::Optional:
                if (value.kind == V::Nil) { out.write(0, 1); return {}; }
                out.write(1, 1);
                return encode(*type.inner, value, out, instances);
            case K::Array: {
                if (value.kind != V::List) return fail("expected an array");
                if (value.list.size() > type.maxLen) return fail("array too long");
                out.write(value.list.size(), bitsFor(type.maxLen));
                for (const NetValue &item : value.list)
                    if (auto r = encode(*type.inner, item, out, instances); !r.ok) return r;
                return {};
            }
            case K::Struct: {
                if (value.kind != V::Struct) return fail("expected a table");
                for (const auto &[key, v] : value.fields) {
                    const bool known = std::ranges::any_of(type.fields, [&](const auto &f) { return f.first == key; });
                    if (!known) return fail("unexpected field '" + key + "'");
                }
                static const NetValue nil;
                for (const auto &[name, fieldType] : type.fields) {
                    const NetValue *field = value.field(name);
                    if (field == nullptr && fieldType->kind != K::Optional) return fail("missing field '" + name + "'");
                    if (auto r = encode(*fieldType, field ? *field : nil, out, instances); !r.ok) { r.error = name + ": " + r.error; return r; }
                }
                return {};
            }
        }
        return fail("bad type");
    }

    CodecResult decode(const NetType &type, BitReader &in, NetValue &value, const InstanceCodec *instances) {
        using K = NetType::Kind;
        using V = NetValue::Kind;
        const auto truncated = [&] { return !in.ok(); };
        switch (type.kind) {
            case K::Bool: value = NetValue::boolean(in.read(1) != 0); break;
            case K::Int: {
                const std::uint64_t q = in.read(bitsFor(static_cast<std::uint64_t>(type.max - type.min)));
                if (truncated()) return fail("truncated");
                if (q > static_cast<std::uint64_t>(type.max - type.min)) return fail("integer out of range");
                value = NetValue::integer(type.min + static_cast<std::int64_t>(q));
                break;
            }
            case K::Float: {
                double v = 0;
                if (auto r = getFloat(in, type.fmin, type.fmax, type.step, v); !r.ok) return r;
                value = NetValue::number(v);
                break;
            }
            case K::String:
            case K::Bytes: {
                const std::uint64_t length = in.read(bitsFor(type.maxLen));
                if (truncated()) return fail("truncated");
                if (length > type.maxLen) return fail("string too long");
                if (in.bitsLeft() < length * 8) return fail("truncated");
                std::string s(static_cast<std::size_t>(length), '\0');
                for (auto &c : s) c = static_cast<char>(in.read(8));
                if (type.kind == K::String && !validText(s)) return fail("string has invalid or control characters");
                value = NetValue::text(std::move(s));
                break;
            }
            case K::Vec3: {
                double c[3];
                for (double &x : c) if (auto r = getFloat(in, -type.fmax, type.fmax, type.step, x); !r.ok) return r;
                value = NetValue::vec3({static_cast<float>(c[0]), static_cast<float>(c[1]), static_cast<float>(c[2])});
                break;
            }
            case K::Color: {
                float c[3];
                for (float &x : c) x = static_cast<float>(in.read(8)) / 255.0f;
                if (truncated()) return fail("truncated");
                value = NetValue::color({c[0], c[1], c[2]});
                break;
            }
            case K::Quat: {
                const int largest = static_cast<int>(in.read(2));
                float c[4] = {0, 0, 0, 0};
                double sum = 0;
                for (int i = 0; i < 4; ++i) {
                    if (i == largest) continue;
                    const double n = (static_cast<double>(in.read(10)) / 1023.0 * 2.0 - 1.0) * kInvSqrt2;
                    c[i] = static_cast<float>(n);
                    sum += n * n;
                }
                if (truncated()) return fail("truncated");
                c[largest] = static_cast<float>(std::sqrt(std::max(0.0, 1.0 - sum)));
                value = NetValue::quat(glm::quat{c[3], c[0], c[1], c[2]});
                break;
            }
            case K::Instance: {
                const auto id = static_cast<std::uint32_t>(in.read(kInstanceBits));
                if (truncated()) return fail("truncated");
                const auto verdict = instances ? instances->decodeable(id, type.className) : InstanceCodec::Decode::Invalid;
                if (verdict == InstanceCodec::Decode::Invalid) return fail("unknown instance");
                if (verdict == InstanceCodec::Decode::Gone) return {false, true, "instance was destroyed"};
                value = NetValue::instance(id);
                break;
            }
            case K::Optional:
                if (in.read(1) == 0) { if (truncated()) return fail("truncated"); value = NetValue{}; break; }
                if (truncated()) return fail("truncated");
                return decode(*type.inner, in, value, instances);
            case K::Array: {
                const std::uint64_t count = in.read(bitsFor(type.maxLen));
                if (truncated()) return fail("truncated");
                if (count > type.maxLen) return fail("array too long");
                value = NetValue{};
                value.kind = V::List;
                for (std::uint64_t i = 0; i < count; ++i) {
                    NetValue item;
                    if (auto r = decode(*type.inner, in, item, instances); !r.ok) return r;
                    value.list.push_back(std::move(item));
                }
                break;
            }
            case K::Struct: {
                value = NetValue{};
                value.kind = V::Struct;
                for (const auto &[name, fieldType] : type.fields) {
                    NetValue field;
                    if (auto r = decode(*fieldType, in, field, instances); !r.ok) { if (!r.gone) r.error = name + ": " + r.error; return r; }
                    value.fields.emplace_back(name, std::move(field));
                }
                break;
            }
        }
        return truncated() ? fail("truncated") : CodecResult{};
    }
}
