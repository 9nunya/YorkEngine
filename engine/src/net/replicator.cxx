#include "engine/net/replicator.hxx"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>

#include "engine/core/instance.hxx"
#include "engine/core/positional_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/bodies.hxx"
#include "engine/physics/instances/physical_instance.hxx"

namespace york::engine::net {
    using reflection::ClassInfo;
    using reflection::PropertyInfo;
    using reflection::PropertyType;
    using reflection::PropertyValue;

    namespace {
        constexpr unsigned kIdBits = 24;
        constexpr double kPositionStep = 1.0 / 256.0;     // ~4 mm
        constexpr double kPositionRange = 16384.0;
        constexpr double kVelocityStep = 1.0 / 64.0;
        constexpr double kVelocityRange = 512.0;
        constexpr std::size_t kMaxStringBytes = 1024;
        constexpr std::size_t kMaxMessageBits = 9000 * 8;   // split reliable batches before this
        constexpr double kSettleSeconds = 0.4;
        constexpr double kTombstoneSeconds = 10.0;

        // Exp-Golomb-ish: 4 payload bits per 5 written, so small numbers are tiny.
        void writeVar(BitWriter &out, std::uint64_t v) {
            do {
                const std::uint64_t chunk = v & 15u;
                v >>= 4;
                out.write(chunk | (v != 0 ? 16u : 0u), 5);
            } while (v != 0);
        }
        bool readVar(BitReader &in, std::uint64_t &v) {
            v = 0;
            for (unsigned shift = 0; shift < 40; shift += 4) {
                const std::uint64_t group = in.read(5);
                if (!in.ok()) return false;
                v |= (group & 15u) << shift;
                if ((group & 16u) == 0) return true;
            }
            return false;
        }
        void writeFloat(BitWriter &out, const double v) { out.write(std::bit_cast<std::uint32_t>(static_cast<float>(v)), 32); }
        bool readFloat(BitReader &in, double &v) {
            const float f = std::bit_cast<float>(static_cast<std::uint32_t>(in.read(32)));
            v = f;
            return in.ok() && !std::isnan(f);   // infinity is real data (an unbreakable joint's BreakForce); NaN never is
        }

        bool continuous(const PropertyInfo &p) {
            return p.name == "Position" || p.name == "Orientation" || p.name == "Velocity" || p.name == "AngularVelocity";
        }

        const char *modeName(const physics::BodyMode mode) {
            switch (mode) {
                case physics::BodyMode::Static: return "Static";
                case physics::BodyMode::Dynamic: return "Dynamic";
                case physics::BodyMode::Kinematic: return "Kinematic";
            }
            return "Static";
        }
        // The variant alternative each property type must hold, and a safe value of it.
        std::size_t expectedIndex(const PropertyType t) {
            switch (t) {
                case PropertyType::Bool: return 0;
                case PropertyType::Number: case PropertyType::Angle: return 1;
                case PropertyType::String: case PropertyType::Enum: return 2;
                case PropertyType::Vector3: case PropertyType::Color: return 3;
                case PropertyType::Rotation: return 4;
                case PropertyType::InstanceRef: return 5;
                case PropertyType::Vector2: case PropertyType::UDim: return 6;
                case PropertyType::Vector4: case PropertyType::UDim2: return 7;
            }
            return 0;
        }
        PropertyValue defaultFor(const PropertyType t) {
            switch (expectedIndex(t)) {
                case 0: return false;
                case 1: return 0.0;
                case 2: return std::string{};
                case 3: return glm::vec3{0};
                case 4: return glm::quat{1, 0, 0, 0};
                case 5: return static_cast<Instance *>(nullptr);
                case 6: return glm::vec2{0};
                default: return glm::vec4{0};
            }
        }

        bool nearlyEqual(const PropertyValue &a, const PropertyValue &b, const PropertyInfo &p) {
            if (a.index() != b.index()) return false;
            const double eps = continuous(p) ? kPositionStep * 0.51 : 1e-6;
            const auto close = [&](double x, double y) { return std::fabs(x - y) <= eps; };
            switch (a.index()) {
                case 0: return std::get<0>(a) == std::get<0>(b);
                case 1: return close(std::get<1>(a), std::get<1>(b));
                case 2: return std::get<2>(a) == std::get<2>(b);
                case 3: { const auto &x = std::get<3>(a), &y = std::get<3>(b); return close(x.x, y.x) && close(x.y, y.y) && close(x.z, y.z); }
                case 4: { const auto &x = std::get<4>(a), &y = std::get<4>(b); return std::fabs(glm::dot(x, y)) > 1.0f - 2e-6f; }
                case 5: return std::get<5>(a) == std::get<5>(b);
                case 6: { const auto &x = std::get<6>(a), &y = std::get<6>(b); return close(x.x, y.x) && close(x.y, y.y); }
                case 7: { const auto &x = std::get<7>(a), &y = std::get<7>(b); return close(x.x, y.x) && close(x.y, y.y) && close(x.z, y.z) && close(x.w, y.w); }
            }
            return false;
        }

        std::int64_t quant(const double v, const double step, const double range) {
            return std::llround(std::clamp(v, -range, range) / step);
        }
    }

    // One replicated instance: its class, which properties travel, and the server's
    // latest reading of each (taken once per tick, shared by every client).
    struct Replicator::Entity {
        std::uint32_t id{};
        Instance *instance{};
        const ClassInfo *cls{};
        std::uint32_t classIndex{};
        std::vector<const PropertyInfo *> props;
        std::vector<PropertyValue> current;
        std::uint32_t parent{};
        std::uint32_t unit{};   // the entity whose position decides this one's streaming
        Replication mode{Replication::Auto};
        bool excluded{false};   // opted out, or under something that is
    };

    // What one client last received of one entity.
    struct KnownEntity {
        std::vector<PropertyValue> sent;
        std::uint32_t parent{};
        double lastContinuousChange{0};
        bool settled{true};
        bool grantSent{false};
    };

    struct Replicator::Client {
        PeerId peer{};
        glm::vec3 viewpoint{0};
        bool haveViewpoint{false};
        glm::vec3 anchor{0};          // where the server last said this player is
        bool haveAnchor{false};
        double viewpointWindow{0};
        int viewpointsInWindow{0};
        double next{0};
        std::uint8_t fastSeq{0};
        double reportWindow{0};
        int reportsInWindow{0};
        std::uint8_t lastReportSeq{0};
        bool haveReportSeq{false};
        std::map<std::uint32_t, KnownEntity> known;   // ordered: parents (lower ids) first
    };

    class Replicator::Impl {
    public:
        Impl(Replicator &owner, World &w, Context c, std::function<bool(const Instance &)> x)
            : self{owner}, world{w}, context{std::move(c)}, exclude{std::move(x)} {}

        Replicator &self;
        World &world;
        Context context;
        std::function<bool(const Instance &)> exclude;
        std::unordered_map<std::uint32_t, Entity> entities;
        std::unordered_map<const Instance *, std::uint32_t> ids;
        std::unordered_map<std::uint32_t, double> tombstones;   // id -> expiry
        std::uint32_t nextId{kWorldId + 1};
        std::map<PeerId, Client> clients;
        bool serverOn{false}, tracking{false};
        bool streaming{false};
        float enter{300.0f}, leave{360.0f};
        // client side
        std::unordered_map<std::uint32_t, Instance *> remote;
        std::unordered_map<const Instance *, std::uint32_t> remoteIds;
        std::vector<std::pair<Instance *, std::pair<const PropertyInfo *, std::uint32_t>>> deferredRefs;
        Event<Instance *, Instance *>::Connection added, removing;
        double now{0};
        std::uint8_t lastFastSeq{0};
        bool haveFastSeq{false};
        // ownership (server): who simulates what, and the mode to give back
        struct OwnerRec { PeerId peer{}; double lastTime{0}; double graceUntil{0}; bool needCorrection{false}; bool hadMode{false}; physics::BodyMode prevMode{physics::BodyMode::Static}; };
        std::unordered_map<std::uint32_t, OwnerRec> owners;
        std::vector<Outgoing> queued;   // grants and revokes, flushed on the next tick
        // ownership (client)
        struct OwnedState { std::vector<PropertyValue> sent; double lastChange{0}; int settleSends{0}; };
        std::unordered_map<std::uint32_t, OwnedState> owned;
        std::unordered_map<std::uint32_t, physics::BodyMode> serverMode;
        bool freezeNonOwned{false};
        double lastReport{-1.0};
        // Received motion of non-owned instances, played back a little late.
        struct Sample { double t{}; glm::vec3 pos{0}; glm::quat rot{1, 0, 0, 0}; };
        struct Track {
            std::vector<Sample> samples;
            const PropertyInfo *posProp{nullptr}, *rotProp{nullptr};
            glm::vec3 pos{0}; glm::quat rot{1, 0, 0, 0};   // newest known values of each, carried into the next sample
        };
        std::unordered_map<std::uint32_t, Track> tracks;
        double lastViewpoint{-1.0};
        std::uint8_t reportSeq{0};

        static PhysicalInstance *physical(Instance *i) { return dynamic_cast<PhysicalInstance *>(i); }

        const std::vector<const ClassInfo *> &replicableClasses() {
            static const std::vector<const ClassInfo *> list = [] {
                std::vector<const ClassInfo *> v;
                for (const ClassInfo &c : reflection::Registry::instance().classes()) v.push_back(&c);
                return v;
            }();
            return list;
        }
        std::uint32_t classIndexOf(const ClassInfo *c) {
            const auto &list = replicableClasses();
            for (std::uint32_t i = 0; i < list.size(); ++i) if (list[i] == c) return i;
            return ~0u;
        }
        static std::vector<const PropertyInfo *> propsOf(const ClassInfo &cls) {
            // Same walk the Registry does for an instance: base classes first.
            std::vector<const PropertyInfo *> out;
            std::vector<const ClassInfo *> chain;
            for (const ClassInfo *c = &cls; c != nullptr; c = c->base.empty() ? nullptr : reflection::Registry::instance().find(c->base))
                chain.push_back(c);
            for (auto it = chain.rbegin(); it != chain.rend(); ++it)
                for (const PropertyInfo &p : (*it)->properties)
                    if (p.get && p.set) out.push_back(&p);
            return out;
        }

        // ---- entity table ------------------------------------------------------------
        std::uint32_t entityOf(const Instance *i) const {
            const auto it = ids.find(i);
            return it == ids.end() ? 0u : it->second;
        }

        void track(Instance &instance) {
            if (&instance == &world || ids.contains(&instance)) return;
            Entity e;
            e.id = nextId++;
            e.instance = &instance;
            e.cls = reflection::Registry::instance().classOf(instance);
            const Instance *parentInstance = instance.parent();
            const bool parentIsWorld = parentInstance == &world;
            const std::uint32_t parentId = parentIsWorld ? kWorldId : entityOf(parentInstance);
            const Entity *parentEntity = parentIsWorld || parentId == 0 ? nullptr : &entities.at(parentId);
            e.parent = parentId;
            e.excluded = parentId == 0 || (parentEntity && parentEntity->excluded) || e.cls == nullptr ||
                         !e.cls->create || exclude(instance);
            if (!e.excluded) {
                e.classIndex = classIndexOf(e.cls);
                e.props = propsOf(*e.cls);
                for (const PropertyInfo *p : e.props) e.current.push_back(defaultFor(p->type));
            }
            // The unit is the topmost positional instance of this branch.
            const bool positional = dynamic_cast<const PositionalInstance *>(&instance) != nullptr;
            const bool parentPositional = parentEntity != nullptr &&
                                          dynamic_cast<const PositionalInstance *>(parentEntity->instance) != nullptr;
            if (positional && !parentPositional) e.unit = e.id;
            else e.unit = parentEntity != nullptr ? parentEntity->unit : 0u;
            ids.emplace(&instance, e.id);
            entities.emplace(e.id, std::move(e));
        }

        void trackTree(Instance &root) {
            track(root);
            for (Instance *d : root.descendants()) track(*d);
        }

        void untrackTree(Instance &root) {
            std::vector<Instance *> all = root.descendants();
            all.push_back(&root);
            for (Instance *i : all) {
                const auto it = ids.find(i);
                if (it == ids.end()) continue;
                tombstones[it->second] = now + kTombstoneSeconds;
                owners.erase(it->second);   // the instance is going; nothing to give back
                entities.erase(it->second);
                ids.erase(it);
            }
        }

        // Follows the World from the first time anyone asks about it: a client, or
        // a script reading or setting how something is replicated. A game played
        // alone need not pay for it with every Instance it makes.
        void ensureTracking() {
            if (!serverOn || tracking) return;
            tracking = true;
            for (Instance *d : world.descendants()) track(*d);
            added = world.DescendantAdded.connect([this](Instance *child, Instance *) { if (child) trackTree(*child); });
            removing = world.DescendantRemoving.connect([this](Instance *child, Instance *) { if (child) untrackTree(*child); });
        }

        // ---- reading and writing one property ----------------------------------------
        // The value as the client will see it: references to what it does not have become null.
        PropertyValue viewFor(const Client &client, const PropertyInfo &, const PropertyValue &value) const {
            if (const auto *ref = std::get_if<Instance *>(&value)) {
                const std::uint32_t id = *ref == &world ? kWorldId : entityOf(*ref);
                if (*ref == nullptr || (id != kWorldId && !client.known.contains(id))) return static_cast<Instance *>(nullptr);
            }
            return value;
        }

        // Always writes exactly what readValue reads, whatever the value (oversize text is cut,
        // an unknown enum becomes its first option): the stream must never go out of step.
        void writeValue(BitWriter &out, const PropertyInfo &p, const PropertyValue &v) {
            switch (p.type) {
                case PropertyType::Bool: out.write(std::get<bool>(v) ? 1 : 0, 1); return;
                case PropertyType::Number: case PropertyType::Angle: writeFloat(out, std::get<double>(v)); return;
                case PropertyType::String: {
                    const auto &s = std::get<std::string>(v);
                    const std::size_t n = std::min(s.size(), kMaxStringBytes);
                    writeVar(out, n);
                    for (std::size_t i = 0; i < n; ++i) out.write(static_cast<unsigned char>(s[i]), 8);
                    return;
                }
                case PropertyType::Enum: {
                    const auto &name = std::get<std::string>(v);
                    const auto it = std::find(p.enumOptions.begin(), p.enumOptions.end(), name);
                    out.write(it == p.enumOptions.end() ? 0 : static_cast<std::uint64_t>(it - p.enumOptions.begin()), bitsFor(p.enumOptions.size() - 1));
                    return;
                }
                case PropertyType::Color: {
                    const auto &c = std::get<glm::vec3>(v);
                    for (const float x : {c.x, c.y, c.z}) out.write(static_cast<std::uint64_t>(std::lround(std::clamp(x, 0.0f, 1.0f) * 255.0f)), 8);
                    return;
                }
                case PropertyType::Vector3: {
                    const auto &c = std::get<glm::vec3>(v);
                    if (!continuous(p)) { for (const float x : {c.x, c.y, c.z}) writeFloat(out, x); return; }
                    // Absolute and quantized: a lost datagram must not corrupt the next one.
                    const bool isPosition = p.name == "Position";
                    const double step = isPosition ? kPositionStep : kVelocityStep;
                    const double range = isPosition ? kPositionRange : kVelocityRange;
                    for (const float x : {c.x, c.y, c.z})
                        out.write(static_cast<std::uint64_t>(quant(x, step, range) + static_cast<std::int64_t>(range / step)), bitsFor(static_cast<std::uint64_t>(2 * range / step)));
                    return;
                }
                case PropertyType::Rotation: {
                    NetType t; t.kind = NetType::Kind::Quat;
                    BitWriter scratch;
                    if (!encode(t, NetValue::quat(std::get<glm::quat>(v)), out, nullptr).ok) out.write(0, 32);   // bad quaternion: identity-ish bits
                    return;
                }
                case PropertyType::InstanceRef: {
                    Instance *target = std::get<Instance *>(v);
                    out.write(target == nullptr ? 0u : target == &world ? kWorldId : entityOf(target), kIdBits);
                    return;
                }
                case PropertyType::Vector2: case PropertyType::UDim: {
                    const auto &c = std::get<glm::vec2>(v);
                    writeFloat(out, c.x); writeFloat(out, c.y);
                    return;
                }
                case PropertyType::Vector4: case PropertyType::UDim2: {
                    const auto &c = std::get<glm::vec4>(v);
                    for (const float x : {c.x, c.y, c.z, c.w}) writeFloat(out, x);
                    return;
                }
            }
        }

        bool readValue(BitReader &in, const PropertyInfo &p, PropertyValue &v, std::uint32_t &refId) {
            switch (p.type) {
                case PropertyType::Bool: v = in.read(1) != 0; return in.ok();
                case PropertyType::Number: case PropertyType::Angle: { double d; if (!readFloat(in, d)) return false; v = d; return true; }
                case PropertyType::String: {
                    std::uint64_t n;
                    if (!readVar(in, n) || n > kMaxStringBytes || in.bitsLeft() < n * 8) return false;
                    std::string s(static_cast<std::size_t>(n), '\0');
                    for (auto &c : s) c = static_cast<char>(in.read(8));
                    v = std::move(s);
                    return in.ok();
                }
                case PropertyType::Enum: {
                    const std::uint64_t i = in.read(bitsFor(p.enumOptions.size() - 1));
                    if (!in.ok() || i >= p.enumOptions.size()) return false;
                    v = std::string{p.enumOptions[static_cast<std::size_t>(i)]};
                    return true;
                }
                case PropertyType::Color: {
                    glm::vec3 c;
                    for (float *x : {&c.x, &c.y, &c.z}) *x = static_cast<float>(in.read(8)) / 255.0f;
                    v = c;
                    return in.ok();
                }
                case PropertyType::Vector3: {
                    glm::vec3 c;
                    if (!continuous(p)) { double d[3]; for (double &x : d) if (!readFloat(in, x)) return false; v = glm::vec3(d[0], d[1], d[2]); return true; }
                    const bool isPosition = p.name == "Position";
                    const double step = isPosition ? kPositionStep : kVelocityStep;
                    const double range = isPosition ? kPositionRange : kVelocityRange;
                    double out[3];
                    for (double &x : out) {
                        const std::uint64_t q = in.read(bitsFor(static_cast<std::uint64_t>(2 * range / step)));
                        if (q > static_cast<std::uint64_t>(2 * range / step)) return false;
                        x = (static_cast<double>(q) - range / step) * step;
                    }
                    if (!in.ok()) return false;
                    c = glm::vec3(static_cast<float>(out[0]), static_cast<float>(out[1]), static_cast<float>(out[2]));
                    v = c;
                    return true;
                }
                case PropertyType::Rotation: {
                    NetType t; t.kind = NetType::Kind::Quat;
                    NetValue value;
                    if (!decode(t, in, value, nullptr).ok) return false;
                    v = value.q;
                    return true;
                }
                case PropertyType::InstanceRef: refId = static_cast<std::uint32_t>(in.read(kIdBits)); v = static_cast<Instance *>(nullptr); return in.ok();
                case PropertyType::Vector2: case PropertyType::UDim: { double a, b; if (!readFloat(in, a) || !readFloat(in, b)) return false; v = glm::vec2(a, b); return true; }
                case PropertyType::Vector4: case PropertyType::UDim2: { double d[4]; for (double &x : d) if (!readFloat(in, x)) return false; v = glm::vec4(d[0], d[1], d[2], d[3]); return true; }
            }
            return false;
        }

        // ---- server --------------------------------------------------------------------
        void snapshot() {
            const auto ctx = context();
            for (auto &[id, e] : entities) {
                if (e.excluded) continue;
                for (std::size_t i = 0; i < e.props.size(); ++i) {
                    try {
                        if (auto value = e.props[i]->get(*e.instance, ctx); value && value->index() == expectedIndex(e.props[i]->type)) {
                            // The server moved something its owner is simulating (a respawn, a teleport): the owner must be told.
                            if (continuous(*e.props[i]))
                                if (const auto own = owners.find(id); own != owners.end() && own->second.peer != self.localPeer_ &&
                                                                          !nearlyEqual(e.current[i], *value, *e.props[i])) {
                                    own->second.needCorrection = true;
                                    own->second.graceUntil = now + 0.5;
                                }
                            e.current[i] = std::move(*value);
                        }
                    } catch (...) {}
                    // The owner's body is held kinematic here; what everyone else is told is the mode it had.
                    if (e.props[i]->name == "BodyMode")
                        if (const auto own = owners.find(id); own != owners.end() && own->second.hadMode)
                            e.current[i] = std::string{modeName(own->second.prevMode)};
                }
                // A re-parent changes both the structure and the unit.
                const std::uint32_t parentId = e.instance->parent() == &world ? kWorldId : entityOf(e.instance->parent());
                e.parent = parentId;
            }
        }

        bool relevant(const Client &client, const Entity &e, const bool wasKnown) const {
            if (e.excluded || e.parent == 0) return false;
            if (e.mode == Replication::Never) return false;
            if (!streaming || e.mode == Replication::Always || !client.haveViewpoint || e.unit == 0) return true;
            const auto unit = entities.find(e.unit);
            if (unit == entities.end()) return true;
            if (unit->second.mode == Replication::Always) return true;
            const auto *positional = dynamic_cast<const PositionalInstance *>(unit->second.instance);
            if (positional == nullptr) return true;
            const float radius = wasKnown ? leave : enter;
            return glm::distance(positional->worldPosition(), client.viewpoint) <= radius;
        }

        void tick(const double t, std::vector<Outgoing> &out) {
            now = t;
            for (auto &q : queued) out.push_back(std::move(q));
            queued.clear();
            std::erase_if(tombstones, [&](const auto &kv) { return kv.second < t; });
            snapshot();
            for (auto &[peer, client] : clients) {
                if (t < client.next) continue;
                client.next = t + 1.0 / std::max(self.rate_, 1.0f);
                build(client, t, out);
            }
        }

        void build(Client &client, const double t, std::vector<Outgoing> &out) {
            // 1. Destroys: no longer relevant, or gone. Only subtree roots are sent.
            std::vector<std::uint32_t> gone;
            for (const auto &[id, known] : client.known) {
                const auto it = entities.find(id);
                if (it == entities.end() || !relevant(client, it->second, true)) gone.push_back(id);
            }
            if (!gone.empty()) {
                const std::unordered_set<std::uint32_t> goneSet{gone.begin(), gone.end()};
                BitWriter w;
                w.write(kDestroy, 3);
                std::vector<std::uint32_t> roots;
                for (const std::uint32_t id : gone) {
                    const auto it = entities.find(id);
                    const std::uint32_t parent = it == entities.end() ? client.known.at(id).parent : it->second.parent;
                    if (!goneSet.contains(parent)) roots.push_back(id);
                }
                writeVar(w, roots.size());
                for (const std::uint32_t id : roots) w.write(id, kIdBits);
                for (const std::uint32_t id : gone) client.known.erase(id);
                self.stats_.destroys += roots.size();
                emit(out, client.peer, true, w);
            }
            // 2. Creates, parents first (ids ascend with creation order).
            std::vector<std::uint32_t> candidates;
            for (const auto &[id, e] : entities)
                if (!client.known.contains(id) && relevant(client, e, false)) candidates.push_back(id);
            std::sort(candidates.begin(), candidates.end());
            BitWriter creates;
            creates.write(kCreate, 3);
            std::vector<std::uint32_t> created;
            for (const std::uint32_t id : candidates) {
                const Entity &e = entities.at(id);
                if (e.parent != kWorldId && !client.known.contains(e.parent) && std::find(created.begin(), created.end(), e.parent) == created.end())
                    continue;   // parent not there yet; next tick
                if (creates.bitCount() > kMaxMessageBits) break;
                created.push_back(id);
            }
            if (!created.empty()) {
                // Mark first so references among the batch resolve as known.
                for (const std::uint32_t id : created) {
                    KnownEntity k;
                    k.parent = entities.at(id).parent;
                    for (const PropertyInfo *p : entities.at(id).props) k.sent.push_back(defaultFor(p->type));
                    client.known.emplace(id, std::move(k));
                }
                writeVar(creates, created.size());
                for (const std::uint32_t id : created) {
                    Entity &e = entities.at(id);
                    KnownEntity &k = client.known.at(id);
                    creates.write(id, kIdBits);
                    writeVar(creates, e.classIndex);
                    creates.write(e.parent, kIdBits);
                    for (std::size_t i = 0; i < e.props.size(); ++i) {
                        const PropertyValue view = viewFor(client, *e.props[i], e.current[i]);
                        writeValue(creates, *e.props[i], view);
                        k.sent[i] = view;
                    }
                }
                self.stats_.creates += created.size();
                emit(out, client.peer, true, creates);
            }
            // 2b. Tell the owner (once the client has the instance) that it now owns it.
            for (const auto &[id, rec] : owners) {
                if (rec.peer != client.peer) continue;
                const auto k = client.known.find(id);
                if (k == client.known.end() || k->second.grantSent) continue;
                BitWriter w;
                w.write(kOwner, 3); w.write(id, kIdBits); w.write(1, 1);
                k->second.grantSent = true;
                emit(out, client.peer, true, w);
            }
            // 2c. The server changed what this client owns (or refused its report): one reliable correction, applied even though it owns it.
            for (auto &[id, rec] : owners) {
                if (rec.peer != client.peer || !rec.needCorrection) continue;
                const auto k = client.known.find(id);
                const auto ent = entities.find(id);
                if (k == client.known.end() || !k->second.grantSent || ent == entities.end()) continue;
                const Entity &e = ent->second;
                std::vector<std::uint32_t> idx;
                for (std::size_t i = 0; i < e.props.size(); ++i) if (continuous(*e.props[i])) idx.push_back(static_cast<std::uint32_t>(i));
                BitWriter w;
                w.write(kUpdate, 3);
                writeVar(w, 1);
                w.write(id, kIdBits);
                writeVar(w, idx.size());
                const unsigned indexBits = bitsFor(e.props.size() ? e.props.size() - 1 : 0);
                for (const std::uint32_t i : idx) { w.write(i, indexBits); writeValue(w, *e.props[i], e.current[i]); k->second.sent[i] = e.current[i]; }
                rec.needCorrection = false;
                rec.lastTime = now;
                emit(out, client.peer, true, w);
            }
            // 3. Differences for what the client already has.
            struct Pending { std::uint32_t id; std::vector<std::uint32_t> slow, quick; };
            std::vector<Pending> slowBatch, fastBatch;
            for (auto &[id, k] : client.known) {
                Entity &e = entities.at(id);
                Pending slow{id, {}, {}}, quick{id, {}, {}};
                const auto ownerIt = owners.find(id);
                const bool ownerIsClient = ownerIt != owners.end() && ownerIt->second.peer == client.peer;
                bool movedNow = false;
                for (std::size_t i = 0; i < e.props.size(); ++i) {
                    const PropertyValue view = viewFor(client, *e.props[i], e.current[i]);
                    if (k.sent[i].index() == view.index() && nearlyEqual(k.sent[i], view, *e.props[i])) continue;
                    // The owner is the source of these: never echo them back.
                    if (continuous(*e.props[i]) && ownerIsClient) { k.sent[i] = view; continue; }
                    if (continuous(*e.props[i])) { quick.slow.push_back(static_cast<std::uint32_t>(i)); movedNow = true; }
                    else slow.slow.push_back(static_cast<std::uint32_t>(i));
                }
                if (movedNow) { k.lastContinuousChange = t; k.settled = false; }
                else if (!k.settled && t - k.lastContinuousChange > kSettleSeconds) {
                    // At rest: send the final continuous values reliably, once.
                    for (std::size_t i = 0; i < e.props.size(); ++i) if (continuous(*e.props[i]) && !ownerIsClient) slow.slow.push_back(static_cast<std::uint32_t>(i));
                    k.settled = true;
                }
                if (!slow.slow.empty()) slowBatch.push_back(std::move(slow));
                if (!quick.slow.empty()) fastBatch.push_back(std::move(quick));
            }
            const auto flush = [&](std::vector<Pending> &batch, const bool isReliable) {
                if (batch.empty()) return;
                std::size_t begin = 0;
                while (begin < batch.size()) {
                    BitWriter part;
                    part.write(isReliable ? kUpdate : kContinuous, 3);
                    // Datagrams can arrive out of order; a stale position must not overwrite a newer one.
                    if (!isReliable) part.write(client.fastSeq++, 8);
                    std::size_t end = begin;
                    BitWriter body;
                    while (end < batch.size() && body.bitCount() < (isReliable ? kMaxMessageBits : 1000 * 8)) {
                        Entity &e = entities.at(batch[end].id);
                        KnownEntity &k = client.known.at(batch[end].id);
                        body.write(batch[end].id, kIdBits);
                        // Unreliable updates can overtake the reliable create of their entity (or
                        // outlive its destroy), and the property widths depend on its class. So each
                        // record carries its own bit length and a receiver that lacks the entity skips it.
                        BitWriter record;
                        BitWriter &target = isReliable ? body : record;
                        writeVar(target, batch[end].slow.size());
                        const unsigned indexBits = bitsFor(e.props.size() ? e.props.size() - 1 : 0);
                        for (const std::uint32_t i : batch[end].slow) {
                            target.write(i, indexBits);
                            const PropertyValue view = viewFor(client, *e.props[i], e.current[i]);
                            writeValue(target, *e.props[i], view);
                            k.sent[i] = view;
                            ++self.stats_.propertyUpdates;
                        }
                        if (!isReliable) {
                            writeVar(body, record.bitCount());
                            BitReader r{record.data()};
                            std::size_t left = record.bitCount();
                            while (left > 0) { const unsigned n = static_cast<unsigned>(std::min<std::size_t>(left, 32)); body.write(r.read(n), n); left -= n; }
                        }
                        ++end;
                    }
                    writeVar(part, end - begin);
                    // Append the body bits after the header bits.
                    BitReader r{body.data()};
                    std::size_t left = body.bitCount();
                    while (left > 0) { const unsigned n = static_cast<unsigned>(std::min<std::size_t>(left, 32)); part.write(r.read(n), n); left -= n; }
                    emit(out, client.peer, isReliable, part);
                    begin = end;
                }
            };
            flush(slowBatch, true);
            flush(fastBatch, false);
        }

        void emit(std::vector<Outgoing> &out, const PeerId peer, const bool reliable, BitWriter &w) {
            auto bytes = w.take();
            (reliable ? self.stats_.bytesReliable : self.stats_.bytesUnreliable) += bytes.size();
            out.push_back({peer, reliable, std::move(bytes)});
        }

        // ---- ownership (server) --------------------------------------------------------
        void releaseOwner(const std::uint32_t id, const bool tell) {
            const auto it = owners.find(id);
            if (it == owners.end()) return;
            const OwnerRec rec = it->second;
            owners.erase(it);
            if (const auto e = entities.find(id); e != entities.end() && rec.hadMode)
                if (auto *ph = physical(e->second.instance)) { try { ph->setBodyMode(rec.prevMode); } catch (...) {} }
            if (!tell) return;
            if (const auto c = clients.find(rec.peer); c != clients.end())
                if (const auto k = c->second.known.find(id); k != c->second.known.end() && k->second.grantSent) {
                    BitWriter w;
                    w.write(kOwner, 3); w.write(id, kIdBits); w.write(0, 1);
                    queued.push_back({rec.peer, true, w.take()});
                    k->second.grantSent = false;
                }
        }

        bool setOwner(Instance &instance, const PeerId peer) {
            const auto it = ids.find(&instance);
            if (it == ids.end()) return false;
            const std::uint32_t id = it->second;
            Entity &e = entities.at(id);
            if (e.excluded || dynamic_cast<PositionalInstance *>(&instance) == nullptr) return false;
            releaseOwner(id, true);
            if (peer == 0) return true;
            OwnerRec rec;
            rec.peer = peer;
            rec.lastTime = now;
            // A remote owner simulates it; here it only follows the reports. The host's own player shares this simulation.
            if (peer != self.localPeer_)
                if (auto *ph = physical(&instance)) {
                    rec.hadMode = true;
                    rec.prevMode = ph->bodyMode();
                    try { ph->setBodyMode(physics::BodyMode::Kinematic); } catch (...) { rec.hadMode = false; }
                }
            owners[id] = rec;
            return true;
        }

        void dropClientOwnership(const PeerId peer) {
            std::vector<std::uint32_t> mine;
            for (const auto &[id, rec] : owners) if (rec.peer == peer) mine.push_back(id);
            for (const std::uint32_t id : mine) releaseOwner(id, false);
        }

        Replicator::Report applyReport(const PeerId from, BitReader &in, const double t) {
            using R = Replicator::Report;
            const auto cit = clients.find(from);
            if (cit == clients.end()) return R::Ignore;
            Client &c = cit->second;
            if (t - c.reportWindow >= 1.0) { c.reportWindow = t; c.reportsInWindow = 0; }
            constexpr int kMaxReportsPerSecond = 40;
            if (++c.reportsInWindow > kMaxReportsPerSecond) return c.reportsInWindow > kMaxReportsPerSecond * 3 ? R::Strike : R::Ignore;
            const auto seq = static_cast<std::uint8_t>(in.read(8));
            if (!in.ok()) return R::Strike;
            if (c.haveReportSeq && static_cast<std::int8_t>(seq - c.lastReportSeq) <= 0) return R::Ignore;   // reordered: older than what we have
            c.lastReportSeq = seq;
            c.haveReportSeq = true;
            std::uint64_t count;
            if (!readVar(in, count) || count == 0 || count > 64) return R::Strike;
            const auto ctx = context();
            for (std::uint64_t n = 0; n < count; ++n) {
                const auto id = static_cast<std::uint32_t>(in.read(kIdBits));
                std::uint64_t changed;
                if (!in.ok() || !readVar(in, changed)) return R::Strike;
                const auto own = owners.find(id);
                const auto ent = entities.find(id);
                // Not theirs (or no longer): the rest of the datagram cannot be parsed, so drop it.
                if (own == owners.end() || own->second.peer != from || ent == entities.end()) return R::Ignore;
                Entity &e = ent->second;
                const unsigned indexBits = bitsFor(e.props.empty() ? 0 : e.props.size() - 1);
                std::vector<std::pair<std::size_t, PropertyValue>> values;
                for (std::uint64_t k = 0; k < changed; ++k) {
                    const std::uint64_t index = in.read(indexBits);
                    if (!in.ok() || index >= e.props.size() || !continuous(*e.props[static_cast<std::size_t>(index)])) return R::Strike;   // only the whitelist
                    PropertyValue value;
                    std::uint32_t ref = 0;
                    if (!readValue(in, *e.props[static_cast<std::size_t>(index)], value, ref)) return R::Strike;
                    values.emplace_back(static_cast<std::size_t>(index), std::move(value));
                }
                // Honest movement: bounded speed since the last report, finite values.
                const double dt = std::max(t - own->second.lastTime, 0.02);
                for (const auto &[index, value] : values) {
                    if (e.props[index]->name != "Position") continue;
                    const auto *to = std::get_if<glm::vec3>(&value);
                    const auto *from3 = std::get_if<glm::vec3>(&e.current[index]);
                    if (to == nullptr || !std::isfinite(to->x + to->y + to->z)) return R::Strike;
                    if (from3 != nullptr && glm::distance(*to, *from3) > 2.0 + self.maxOwnerSpeed_ * dt) {
                        // Reports still in flight from before a server move are not cheating; anything later is.
                        const bool grace = t < own->second.graceUntil;
                        own->second.needCorrection = true;   // put the owner back where the server says it is
                        if (grace) return R::Ignore;
                        own->second.graceUntil = t + 0.5;
                        return R::Strike;
                    }
                }
                for (const auto &[index, value] : values) {
                    try { e.props[index]->set(*e.instance, value, ctx); } catch (...) {}
                    e.current[index] = value;
                }
                own->second.lastTime = t;
            }
            return R::Ok;
        }

        // ---- client --------------------------------------------------------------------
        Instance *lookup(const std::uint32_t id) {
            if (id == kWorldId) return &world;
            const auto it = remote.find(id);
            return it == remote.end() ? nullptr : it->second;
        }

        Replicator::Report applyViewpoint(const PeerId from, BitReader &in, const double t) {
            using R = Replicator::Report;
            const auto cit = clients.find(from);
            if (cit == clients.end()) return R::Ignore;
            Client &c = cit->second;
            if (t - c.viewpointWindow >= 1.0) { c.viewpointWindow = t; c.viewpointsInWindow = 0; }
            constexpr int kMaxPerSecond = 10;
            if (++c.viewpointsInWindow > kMaxPerSecond) return c.viewpointsInWindow > kMaxPerSecond * 4 ? R::Strike : R::Ignore;
            double v[3];
            for (double &x : v) if (!readFloat(in, x)) return R::Strike;   // NaN or truncated
            glm::vec3 position{static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])};
            if (std::fabs(position.x) > kPositionRange || std::fabs(position.y) > kPositionRange || std::fabs(position.z) > kPositionRange) return R::Strike;
            // A client may not look further from where the server put it than the streaming radius allows.
            if (c.haveAnchor) {
                const glm::vec3 offset = position - c.anchor;
                const float length = glm::length(offset);
                if (length > enter) position = c.anchor + offset * (enter / length);
            }
            c.viewpoint = position;
            c.haveViewpoint = true;
            return R::Ok;
        }

        void collectViewpoint(const double t, const glm::vec3 position, std::vector<Outgoing> &out) {
            if (t - lastViewpoint < 0.2) return;
            lastViewpoint = t;
            BitWriter w;
            w.write(kOwner, 3);
            w.write(1, 1);   // a viewpoint
            writeFloat(w, position.x); writeFloat(w, position.y); writeFloat(w, position.z);
            out.push_back({0, false, w.take()});
        }

        // ---- interpolation (client) ----------------------------------------------------
        void addSample(const std::uint32_t id, Instance &instance, const PropertyInfo &p, const PropertyValue &value) {
            Track &track = tracks[id];
            if (track.posProp == nullptr && track.rotProp == nullptr) {
                const ClassInfo *cls = reflection::Registry::instance().classOf(instance);
                if (cls != nullptr)
                    for (const PropertyInfo *q : propsOf(*cls)) {
                        if (q->name == "Position") track.posProp = q;
                        else if (q->name == "Orientation") track.rotProp = q;
                    }
                const auto ctx = context();
                try {
                    if (track.posProp) if (auto v = track.posProp->get(instance, ctx); v && std::holds_alternative<glm::vec3>(*v)) track.pos = std::get<glm::vec3>(*v);
                    if (track.rotProp) if (auto v = track.rotProp->get(instance, ctx); v && std::holds_alternative<glm::quat>(*v)) track.rot = std::get<glm::quat>(*v);
                } catch (...) {}
            }
            if (p.name == "Position") { if (const auto *v = std::get_if<glm::vec3>(&value)) track.pos = *v; }
            else if (const auto *q = std::get_if<glm::quat>(&value)) track.rot = *q;
            // A jump this size is a teleport, not motion: do not slide across the map.
            if (!track.samples.empty() && glm::distance(track.samples.back().pos, track.pos) > 25.0f) track.samples.clear();
            // Motion after a rest starts from where it rested, a moment before: no slide from the last time it moved.
            if (!track.samples.empty() && now - track.samples.back().t > 0.15)
                track.samples.push_back({now - 0.05, track.samples.back().pos, track.samples.back().rot});
            track.samples.push_back({now, track.pos, track.rot});
            if (track.samples.size() > 64) track.samples.erase(track.samples.begin());
        }

        void interpolate(const double t) {
            const double playhead = t - self.interpolationDelay_;
            const auto ctx = context();
            for (auto it = tracks.begin(); it != tracks.end();) {
                Instance *instance = lookup(it->first);
                if (instance == nullptr || owned.contains(it->first)) { it = tracks.erase(it); continue; }
                Track &track = it->second;
                auto &v = track.samples;
                // Drop what the playhead has passed, keeping the sample just before it.
                while (v.size() > 2 && v[1].t <= playhead) v.erase(v.begin());
                if (!v.empty()) {
                    glm::vec3 pos = v.front().pos;
                    glm::quat rot = v.front().rot;
                    if (v.size() >= 2 && playhead > v[0].t) {
                        const double span = v[1].t - v[0].t;
                        const float f = span > 1e-6 ? static_cast<float>(std::clamp((playhead - v[0].t) / span, 0.0, 1.0)) : 1.0f;
                        pos = glm::mix(v[0].pos, v[1].pos, f);
                        rot = glm::slerp(v[0].rot, v[1].rot, f);
                    }
                    try {
                        if (track.posProp) track.posProp->set(*instance, PropertyValue{pos}, ctx);
                        if (track.rotProp) track.rotProp->set(*instance, PropertyValue{rot}, ctx);
                    } catch (...) {}
                }
                ++it;
            }
        }

        // ---- ownership (client) --------------------------------------------------------
        // Non-owned physical instances are held kinematic on a client; an owned one runs the mode the server gave it.
        void enforce(const std::uint32_t id) {
            if (!freezeNonOwned) return;
            auto *ph = physical(lookup(id));
            if (ph == nullptr) return;
            physics::BodyMode want = physics::BodyMode::Kinematic;
            if (owned.contains(id)) { const auto m = serverMode.find(id); if (m != serverMode.end()) want = m->second; else return; }
            try { ph->setBodyMode(want); } catch (...) {}
        }
        void noteServerMode(const std::uint32_t id, Instance *instance) {
            if (auto *ph = physical(instance)) { serverMode[id] = ph->bodyMode(); enforce(id); }
        }

        bool applyGrant(BitReader &in) {
            const auto id = static_cast<std::uint32_t>(in.read(kIdBits));
            const bool grant = in.read(1) != 0;
            if (!in.ok()) return false;
            if (lookup(id) == nullptr) return true;   // destroyed since
            if (grant) { owned.try_emplace(id); tracks.erase(id); } else owned.erase(id);
            enforce(id);
            return true;
        }

        void collectReports(const double t, std::vector<Outgoing> &out) {
            if (owned.empty() || t - lastReport < 1.0 / 20.0) return;
            lastReport = t;
            const auto ctx = context();
            BitWriter body;
            std::uint64_t count = 0;
            for (auto &[id, state] : owned) {
                Instance *instance = lookup(id);
                if (instance == nullptr) continue;
                const ClassInfo *cls = reflection::Registry::instance().classOf(*instance);
                if (cls == nullptr) continue;
                const auto props = propsOf(*cls);
                if (state.sent.size() != props.size()) { state.sent.clear(); for (const auto *p : props) state.sent.push_back(defaultFor(p->type)); state.lastChange = t; state.settleSends = 0; }
                std::vector<std::pair<std::size_t, PropertyValue>> send;
                bool changed = false;
                std::vector<std::pair<std::size_t, PropertyValue>> all;
                for (std::size_t i = 0; i < props.size(); ++i) {
                    if (!continuous(*props[i])) continue;
                    try {
                        auto value = props[i]->get(*instance, ctx);
                        if (!value || value->index() != expectedIndex(props[i]->type)) continue;
                        all.emplace_back(i, *value);
                        if (!nearlyEqual(state.sent[i], *value, *props[i])) { send.emplace_back(i, *value); changed = true; }
                    } catch (...) {}
                }
                if (changed) { state.lastChange = t; state.settleSends = 0; }
                else if (state.settleSends < 2 && t - state.lastChange >= 0.25 * (state.settleSends + 1)) { send = all; ++state.settleSends; }   // a lost datagram must not leave the final pose wrong
                if (send.empty()) continue;
                const unsigned indexBits = bitsFor(props.empty() ? 0 : props.size() - 1);
                body.write(id, kIdBits);
                writeVar(body, send.size());
                for (const auto &[i, value] : send) { body.write(i, indexBits); writeValue(body, *props[i], value); state.sent[i] = value; }
                ++count;
                if (count >= 32) break;
            }
            if (count == 0) return;
            BitWriter w;
            w.write(kOwner, 3);
            w.write(0, 1);   // an owner report (1 would be a viewpoint)
            w.write(reportSeq++, 8);
            writeVar(w, count);
            BitReader r{body.data()};
            std::size_t left = body.bitCount();
            while (left > 0) { const unsigned n = static_cast<unsigned>(std::min<std::size_t>(left, 32)); w.write(r.read(n), n); left -= n; }
            out.push_back({0, false, w.take()});
        }

        bool applyMessage(const std::uint8_t type, BitReader &in) {
            const auto ctx = context();
            if (type == kContinuous) {
                const auto seq = static_cast<std::uint8_t>(in.read(8));
                if (!in.ok()) return false;
                if (haveFastSeq && static_cast<std::int8_t>(seq - lastFastSeq) <= 0) return true;   // older than what we have
                lastFastSeq = seq;
                haveFastSeq = true;
            }
            std::uint64_t count;
            if (!readVar(in, count) || count > 100000) return false;
            if (type == kDestroy) {
                for (std::uint64_t n = 0; n < count; ++n) {
                    const auto id = static_cast<std::uint32_t>(in.read(kIdBits));
                    if (!in.ok()) return false;
                    forgetRemote(id);
                }
                return true;
            }
            if (type == kCreate) {
                const auto &classes = replicableClasses();
                for (std::uint64_t n = 0; n < count; ++n) {
                    const auto id = static_cast<std::uint32_t>(in.read(kIdBits));
                    std::uint64_t classIndex;
                    if (!readVar(in, classIndex) || classIndex >= classes.size()) return false;
                    const auto parentId = static_cast<std::uint32_t>(in.read(kIdBits));
                    if (!in.ok() || id == 0 || id == kWorldId || remote.contains(id)) return false;
                    const ClassInfo &cls = *classes[static_cast<std::size_t>(classIndex)];
                    if (!cls.create) return false;
                    const auto props = propsOf(cls);
                    std::unique_ptr<Instance> made = cls.create();
                    Instance *raw = made.get();
                    // Properties are applied before the instance joins the tree.
                    std::vector<std::pair<const PropertyInfo *, std::uint32_t>> refs;
                    for (const PropertyInfo *p : props) {
                        PropertyValue value;
                        std::uint32_t ref = 0;
                        if (!readValue(in, *p, value, ref)) return false;
                        if (p->type == PropertyType::InstanceRef) { refs.emplace_back(p, ref); continue; }
                        try { p->set(*raw, value, ctx); } catch (...) {}
                    }
                    Instance *parent = lookup(parentId);
                    if (parent == nullptr) return false;
                    remote.emplace(id, raw);
                    remoteIds.emplace(raw, id);
                    parent->addChild(std::move(made));
                    for (const auto &[p, ref] : refs) setRef(*raw, *p, ref, ctx);
                    noteServerMode(id, raw);
                }
                return true;
            }
            // Updates: entity, changed property list.
            for (std::uint64_t n = 0; n < count; ++n) {
                const auto id = static_cast<std::uint32_t>(in.read(kIdBits));
                std::uint64_t recordBits = 0;
                if (type == kContinuous) {
                    if (!in.ok() || !readVar(in, recordBits) || recordBits > in.bitsLeft()) return false;
                    if (lookup(id) == nullptr) {   // not created here (yet), or already destroyed: skip its record
                        for (std::uint64_t left = recordBits; left > 0;) {
                            const unsigned step = static_cast<unsigned>(std::min<std::uint64_t>(left, 32));
                            (void)in.read(step);
                            left -= step;
                        }
                        continue;
                    }
                }
                const std::size_t leftAtStart = in.bitsLeft();
                std::uint64_t changed;
                if (!in.ok() || !readVar(in, changed)) return false;
                Instance *target = lookup(id);
                std::vector<const PropertyInfo *> props;
                if (target != nullptr) props = propsOf(*reflection::Registry::instance().classOf(*target));
                // An update for something already destroyed here still has to be parsed through.
                const unsigned indexBits = bitsFor(props.empty() ? 0 : props.size() - 1);
                for (std::uint64_t k = 0; k < changed; ++k) {
                    const std::uint64_t index = in.read(indexBits);
                    if (!in.ok() || target == nullptr || index >= props.size()) return false;
                    const PropertyInfo &p = *props[static_cast<std::size_t>(index)];
                    PropertyValue value;
                    std::uint32_t ref = 0;
                    if (!readValue(in, p, value, ref)) return false;
                    if (p.type == PropertyType::InstanceRef) { setRef(*target, p, ref, ctx); continue; }
                    // This client is the source of its own motion: the unreliable stream is ignored. A reliable
                    // update of an owned instance's motion is the server correcting it, and is applied.
                    const bool ownedHere = owned.contains(id);
                    if (continuous(p) && ownedHere && type == kContinuous) continue;
                    if (freezeNonOwned && !ownedHere && (p.name == "Position" || p.name == "Orientation")) { addSample(id, *target, p, value); continue; }
                    try { p.set(*target, value, ctx); } catch (...) {}
                    if (p.name == "BodyMode") noteServerMode(id, target);
                }
                if (type == kContinuous && leftAtStart - in.bitsLeft() != recordBits) return false;   // record length lied
            }
            return true;
        }

        void setRef(Instance &target, const PropertyInfo &p, const std::uint32_t id, const reflection::PropertyContext &ctx) {
            Instance *to = id == 0 ? nullptr : lookup(id);
            try { p.set(target, PropertyValue{to}, ctx); } catch (...) {}
        }

        void forgetRemote(const std::uint32_t id) {
            const auto it = remote.find(id);
            if (it == remote.end()) return;
            Instance *instance = it->second;
            tombstones[id] = now + kTombstoneSeconds;
            // The whole subtree goes with it.
            std::vector<Instance *> all = instance->descendants();
            all.push_back(instance);
            for (Instance *i : all) {
                const auto r = remoteIds.find(i);
                if (r == remoteIds.end()) continue;
                tombstones[r->second] = now + kTombstoneSeconds;
                owned.erase(r->second);
                serverMode.erase(r->second);
                tracks.erase(r->second);
                remote.erase(r->second);
                remoteIds.erase(r);
            }
            if (tombstones.size() > 20000) tombstones.clear();
            instance->destroy();
        }
    };

    Replicator::Replicator(World &world, Context context, std::function<bool(const Instance &)> excluded)
        : impl_{std::make_unique<Impl>(*this, world, std::move(context), std::move(excluded))} {}
    Replicator::~Replicator() {
        impl_->added.disconnect();
        impl_->removing.disconnect();
    }

    void Replicator::enableServer() { impl_->serverOn = true; }
    void Replicator::setStreaming(const bool on, const float enter, const float exit) {
        impl_->streaming = on; impl_->enter = enter; impl_->leave = std::max(exit, enter);
    }
    void Replicator::addClient(const PeerId peer) { impl_->ensureTracking(); impl_->clients[peer].peer = peer; }
    void Replicator::removeClient(const PeerId peer) { impl_->dropClientOwnership(peer); impl_->clients.erase(peer); }
    void Replicator::setViewpoint(const PeerId peer, const glm::vec3 position) {
        if (const auto it = impl_->clients.find(peer); it != impl_->clients.end()) { it->second.viewpoint = position; it->second.haveViewpoint = true; it->second.anchor = position; it->second.haveAnchor = true; }
    }
    void Replicator::setReplication(Instance &instance, const Replication mode) {
        impl_->ensureTracking();
        const auto it = impl_->ids.find(&instance);
        if (it == impl_->ids.end()) return;
        impl_->entities.at(it->second).mode = mode;
        // Never opts the whole branch out; the others re-include it.
        const bool never = mode == Replication::Never;
        for (Instance *d : instance.descendants())
            if (const auto child = impl_->ids.find(d); child != impl_->ids.end() && never)
                impl_->entities.at(child->second).mode = Replication::Never;
    }
    Replication Replicator::replication(const Instance &instance) const {
        impl_->ensureTracking();
        const auto it = impl_->ids.find(&instance);
        return it == impl_->ids.end() ? Replication::Never : impl_->entities.at(it->second).mode;
    }
    void Replicator::tick(const double now, std::vector<Outgoing> &out) {
        if (!impl_->tracking) return;
        stats_.entities = impl_->entities.size();
        impl_->tick(now, out);
    }
    bool Replicator::apply(const std::uint8_t messageType, BitReader &in) { return impl_->applyMessage(messageType, in); }
    bool Replicator::applyGrant(BitReader &in) { return impl_->applyGrant(in); }
    void Replicator::collectReports(const double now, std::vector<Outgoing> &out) { impl_->collectReports(now, out); }
    bool Replicator::ownsAny() const { return !impl_->owned.empty(); }
    bool Replicator::isOwned(const Instance &instance) const {
        const auto it = impl_->remoteIds.find(&instance);
        return it != impl_->remoteIds.end() && impl_->owned.contains(it->second);
    }
    void Replicator::setFreezeNonOwned(const bool on) { impl_->freezeNonOwned = on; }
    void Replicator::setClock(const double now) { impl_->now = now; }
    void Replicator::interpolate(const double now) { impl_->now = now; impl_->interpolate(now); }
    bool Replicator::setOwner(Instance &instance, const PeerId peer) { impl_->ensureTracking(); return impl_->setOwner(instance, peer); }
    PeerId Replicator::ownerOf(const Instance &instance) const {
        const auto it = impl_->ids.find(&instance);
        if (it == impl_->ids.end()) return 0;
        const auto o = impl_->owners.find(it->second);
        return o == impl_->owners.end() ? 0 : o->second.peer;
    }
    Replicator::Report Replicator::applyViewpoint(const PeerId from, BitReader &in, const double now) { return impl_->applyViewpoint(from, in, now); }
    void Replicator::collectViewpoint(const double now, const glm::vec3 position, std::vector<Outgoing> &out) { impl_->collectViewpoint(now, position, out); }
    Replicator::Report Replicator::applyReport(const PeerId from, BitReader &in, const double now) { return impl_->applyReport(from, in, now); }

    bool Replicator::isReplicated(const Instance &instance) const {
        if (impl_->serverOn) {
            impl_->ensureTracking();
            const auto it = impl_->ids.find(&instance);
            return it != impl_->ids.end() && !impl_->entities.at(it->second).excluded;
        }
        return impl_->remoteIds.contains(&instance);
    }
    std::uint32_t Replicator::idOf(const Instance *instance) const {
        if (instance == &impl_->world) return kWorldId;
        impl_->ensureTracking();
        if (impl_->serverOn) return impl_->entityOf(instance);
        const auto it = impl_->remoteIds.find(instance);
        return it == impl_->remoteIds.end() ? 0u : it->second;
    }
    Instance *Replicator::find(const std::uint32_t id) const {
        if (id == kWorldId) return &impl_->world;
        if (impl_->serverOn) {
            impl_->ensureTracking();
            const auto it = impl_->entities.find(id);
            return it == impl_->entities.end() ? nullptr : it->second.instance;
        }
        return impl_->lookup(id);
    }

    bool Replicator::knownTo(const PeerId peer, const std::uint32_t id) const {
        if (localPeer_ != 0 && peer == localPeer_) return impl_->entities.contains(id) || id == kWorldId;
        if (id == kWorldId) return true;
        const auto it = impl_->clients.find(peer);
        return it != impl_->clients.end() && it->second.known.contains(id);
    }

    bool Replicator::encodeable(const std::uint32_t id, const std::string &className) const {
        Instance *instance = find(id);
        if (instance == nullptr) return false;
        if (impl_->serverOn && !knownTo(encodePeer_, id)) return false;
        if (className.empty()) return true;
        const auto &registry = reflection::Registry::instance();
        for (const ClassInfo *c = registry.classOf(*instance); c; c = c->base.empty() ? nullptr : registry.find(c->base))
            if (c->name == className) return true;
        return false;
    }

    InstanceCodec::Decode Replicator::decodeable(const std::uint32_t id, const std::string &className) const {
        Instance *instance = nullptr;
        if (id == kWorldId) instance = &impl_->world;
        else if (impl_->serverOn) { const auto it = impl_->entities.find(id); if (it != impl_->entities.end()) instance = it->second.instance; }
        else instance = impl_->lookup(id);
        if (instance == nullptr) return impl_->tombstones.contains(id) ? Decode::Gone : Decode::Invalid;
        if (impl_->serverOn && !knownTo(decodePeer_, id)) return impl_->tombstones.contains(id) ? Decode::Gone : Decode::Invalid;
        if (className.empty()) return Decode::Ok;
        for (const ClassInfo *c = reflection::Registry::instance().classOf(*instance); c; c = c->base.empty() ? nullptr : reflection::Registry::instance().find(c->base))
            if (c->name == className) return Decode::Ok;
        return Decode::Invalid;
    }

    std::uint64_t Replicator::layoutHash() const {
        std::string text;
        for (const ClassInfo &c : reflection::Registry::instance().classes()) {
            text += std::string{c.name} + "(";
            for (const PropertyInfo *p : Impl::propsOf(c)) text += std::string{p->name} + ":" + std::to_string(static_cast<int>(p->type)) + ",";
            text += ")";
        }
        return hashString(text);
    }
}
