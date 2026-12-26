#include "engine/fluid/fluid_instance.hxx"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <stdexcept>

namespace york::engine {
    namespace {
        float checked(const float value, const float lo, const float hi, const char *what) {
            if (!std::isfinite(value))
                throw std::invalid_argument(std::string{what} + " must be finite");
            return std::clamp(value, lo, hi);
        }

        bool finite(const glm::vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

        // xorshift32: small, fast and the same everywhere, so an emit is
        // reproducible (headless tests, replays).
        float next(std::uint32_t &state) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return static_cast<float>(state & 0xFFFFFFu) / static_cast<float>(0xFFFFFF);
        }

        // Two unit vectors across `axis`.
        void across(const glm::vec3 axis, glm::vec3 &u, glm::vec3 &w) {
            const glm::vec3 helper = std::abs(axis.y) < 0.9f ? glm::vec3{0.0f, 1.0f, 0.0f} : glm::vec3{1.0f, 0.0f, 0.0f};
            u = glm::normalize(glm::cross(helper, axis));
            w = glm::cross(axis, u);
        }

        // The `count` points of the cubic lattice (spacing s, one point on
        // the centre) nearest the centre: a lattice-packed ball.
        std::vector<glm::vec3> latticeBall(const int count, const float s) {
            const float radius = std::cbrt(3.0f * static_cast<float>(count) / (4.0f * std::numbers::pi_v<float>)) * s;
            const int reach = static_cast<int>(std::ceil(radius / s)) + 1;
            std::vector<glm::vec3> points;
            points.reserve(static_cast<std::size_t>((2 * reach + 1) * (2 * reach + 1) * (2 * reach + 1)));
            for (int z = -reach; z <= reach; ++z)
                for (int y = -reach; y <= reach; ++y)
                    for (int x = -reach; x <= reach; ++x)
                        points.emplace_back(static_cast<float>(x) * s, static_cast<float>(y) * s, static_cast<float>(z) * s);
            const auto nearer = [](const glm::vec3 &a, const glm::vec3 &b) {
                const float da = glm::dot(a, a), db = glm::dot(b, b);
                // Ties broken by position, so the choice is the same everywhere.
                if (da != db) return da < db;
                if (a.x != b.x) return a.x < b.x;
                if (a.y != b.y) return a.y < b.y;
                return a.z < b.z;
            };
            const auto keep = std::min<std::size_t>(static_cast<std::size_t>(count), points.size());
            std::partial_sort(points.begin(), points.begin() + static_cast<std::ptrdiff_t>(keep), points.end(), nearer);
            points.resize(keep);
            return points;
        }
    }

    FluidInstance::FluidInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)} {
        wallRuns_.setSettings(FluidMaterialInstance{}.wallRunSettings());
    }

    FluidInstance::~FluidInstance() { materialGone_.disconnect(); }

    void FluidInstance::setMaterial(FluidMaterialInstance *material) {
        materialGone_.disconnect();
        material_ = material;
        if (material_ != nullptr)
            materialGone_ = material_->Destroying.connect([this](Instance *) {
                material_ = nullptr;
                materialGone_.disconnect();
            });
    }

    const FluidMaterialInstance *FluidInstance::effectiveMaterial() const {
        if (material_ != nullptr && !material_->isDestroyed())
            return material_;
        for (const Instance *child : children())
            if (const auto *found = dynamic_cast<const FluidMaterialInstance *>(child))
                return found;
        return nullptr;
    }

    void FluidInstance::setParticleSize(const float metres) {
        particleSize_ = checked(metres, 0.001f, 0.1f, "ParticleSize");
    }
    void FluidInstance::setMaxParticles(const int count) { maxParticles_ = std::clamp(count, 0, kMaxParticlesLimit); }
    void FluidInstance::setLifetime(const float seconds) { lifetime_ = checked(seconds, 0.0f, 1.0e6f, "Lifetime"); }
    void FluidInstance::setShutterTime(const float seconds) { shutterTime_ = checked(seconds, 0.0f, 0.5f, "ShutterTime"); }
    void FluidInstance::setMaxStretch(const float radii) { maxStretch_ = checked(radii, 1.0f, 24.0f, "MaxStretch"); }

    int FluidInstance::room() const noexcept { return std::max(0, maxParticles_ - particleCount()); }

    void FluidInstance::push(const glm::vec3 position, const glm::vec3 velocity) {
        pending_.push_back(Pending{position, velocity});
        ++sinceReport_;
    }

    int FluidInstance::emit(const glm::vec3 origin, const glm::vec3 velocity, const float volume, const float spread) {
        if (!finite(origin) || !finite(velocity))
            throw std::invalid_argument("Emit needs a finite origin and velocity");
        if (!std::isfinite(volume) || volume < 0.0f)
            throw std::invalid_argument("Emit needs a volume of 0 or more");
        const float cone = std::isfinite(spread) ? std::clamp(spread, 0.0f, std::numbers::pi_v<float>) : 0.0f;
        const FluidMaterialInstance *made = effectiveMaterial();
        if (threadsOn_ && volume > 0.0f && volume <= kMostThreaded && (made == nullptr || made->elasticity() <= 0.0f)) {
            if (volume <= 1.3e-7f) threads_.drop(origin, velocity, volume, 0.004f);
            else threads_.splash(origin, velocity, volume, std::max(cone, 0.1f));
            return std::max(1, static_cast<int>(volume / kParticleVolume));
        }
        const float wanted = carry_ + volume / kParticleVolume;
        int count = static_cast<int>(std::floor(std::min(wanted, static_cast<float>(kMaxParticlesLimit))));
        carry_ = std::clamp(wanted - static_cast<float>(count), 0.0f, 1.0f);
        count = std::min(count, room());
        if (count <= 0)
            return 0;
        const float speed = glm::length(velocity);
        glm::vec3 axis{0.0f, 1.0f, 0.0f}, u, w;
        if (speed > 0.0f)
            axis = velocity / speed;
        across(axis, u, w);
        const float cosCone = std::cos(cone);
        for (const glm::vec3 &offset : latticeBall(count, kSpacing)) {
            glm::vec3 moving = velocity;
            if (cone > 0.0f && speed > 0.0f) {
                // Uniform over the spherical cap within the cone.
                const float cosTheta = 1.0f - next(seed_) * (1.0f - cosCone);
                const float sinTheta = std::sqrt(std::max(0.0f, 1.0f - cosTheta * cosTheta));
                const float phi = 2.0f * std::numbers::pi_v<float> * next(seed_);
                moving = speed * (axis * cosTheta + (u * std::cos(phi) + w * std::sin(phi)) * sinTheta);
            }
            push(origin + offset, moving);
        }
        return count;
    }

    void FluidInstance::emitStream(const glm::vec3 origin, const glm::vec3 velocity, const float radius,
                                   const float flowRate, const float duration) {
        if (!finite(origin) || !finite(velocity))
            throw std::invalid_argument("EmitStream needs a finite origin and velocity");
        const float speed = glm::length(velocity);
        if (!(speed > 1.0e-3f))
            throw std::invalid_argument("EmitStream needs a velocity to pour along");
        if (!std::isfinite(radius) || radius < 0.0f || !std::isfinite(flowRate) || flowRate < 0.0f ||
            !std::isfinite(duration) || duration < 0.0f)
            throw std::invalid_argument("EmitStream needs a radius, flow rate and duration of 0 or more");
        if (duration <= 0.0f || flowRate <= 0.0f)
            return;
        const FluidMaterialInstance *made = effectiveMaterial();
        if (threadsOn_ && radius <= kThinStream && (made == nullptr || made->elasticity() <= 0.0f)) {
            const float most = std::numbers::pi_v<float> * radius * radius * speed;
            thinStreams_.push_back({++streamId_, origin, velocity, std::min(flowRate, most), duration, std::nullopt});
            return;
        }
        const glm::vec3 axis = velocity / speed;
        glm::vec3 u, w;
        across(axis, u, w);
        // A layer every kSpacing of travel carries kSpacing^3 per particle:
        // the flow sets how many particles a layer holds, taken nearest the
        // jet's axis from the disk's lattice.
        const auto wanted = std::max(1, static_cast<int>(std::lround(flowRate / (kSpacing * kSpacing * speed))));
        const int reach = static_cast<int>(std::ceil(radius / kSpacing));
        std::vector<glm::vec2> disk;
        for (int j = -reach; j <= reach; ++j)
            for (int i = -reach; i <= reach; ++i) {
                const glm::vec2 p{static_cast<float>(i) * kSpacing, static_cast<float>(j) * kSpacing};
                if (glm::dot(p, p) <= radius * radius + 1.0e-9f)
                    disk.push_back(p);
            }
        std::ranges::sort(disk, [](const glm::vec2 a, const glm::vec2 b) {
            const float da = glm::dot(a, a), db = glm::dot(b, b);
            if (da != db) return da < db;
            if (a.x != b.x) return a.x < b.x;
            return a.y < b.y;
        });
        disk.resize(std::min(disk.size(), static_cast<std::size_t>(wanted)));
        Stream stream;
        stream.origin = origin;
        stream.velocity = velocity;
        stream.remaining = duration;
        // The first layer leaves at once.
        stream.travelled = kSpacing;
        for (const glm::vec2 p : disk)
            stream.layer.push_back(u * p.x + w * p.y);
        streams_.push_back(std::move(stream));
    }

    void FluidInstance::pourThreads(const float seconds, const glm::vec3 gravity) {
        for (ThinStream &stream : thinStreams_) {
            const float span = std::min(seconds, stream.remaining);
            stream.remaining -= seconds;
            if (span > 0.0f && stream.far)
                threads_.sheet(stream.id, stream.origin, *stream.far, stream.velocity, stream.flowRate * span, span, gravity);
            else if (span > 0.0f) threads_.pour(stream.id, stream.origin, stream.velocity, stream.flowRate * span, span, gravity);
        }
        std::erase_if(thinStreams_, [](const ThinStream &stream) { return stream.remaining <= 0.0f; });
    }

    void FluidInstance::pour(const glm::vec3 a, const glm::vec3 b, const glm::vec3 velocity, const float flowRate, const float seconds) {
        if (!finite(a) || !finite(b) || !finite(velocity)) throw std::invalid_argument("Pour needs a finite line and velocity");
        if (!std::isfinite(flowRate) || flowRate < 0.0f || !std::isfinite(seconds) || seconds < 0.0f)
            throw std::invalid_argument("Pour needs a flow rate and a duration of 0 or more");
        if (flowRate > 0.0f && seconds > 0.0f) thinStreams_.push_back({++streamId_, a, velocity, flowRate, seconds, b});
    }

    void FluidInstance::splash(const glm::vec3 origin, const glm::vec3 velocity, const float volume, const float spread) {
        if (!finite(origin) || !finite(velocity)) throw std::invalid_argument("Splash needs a finite origin and velocity");
        if (!std::isfinite(volume) || volume < 0.0f) throw std::invalid_argument("Splash needs a volume of 0 or more");
        threads_.splash(origin, velocity, volume,
                        std::isfinite(spread) ? std::clamp(spread, 0.0f, std::numbers::pi_v<float>) : 0.0f);
    }

    bool FluidInstance::bleed(MeshPartInstance &mesh, const std::uint32_t vertex, const float volume) {
        if (!std::isfinite(volume) || volume < 0.0f) throw std::invalid_argument("Bleed needs a volume of 0 or more");
        const auto at = mesh.skinPointAtVertex(vertex);
        if (!at) return false;
        skinRuns_.feed(mesh, *at, volume);
        return true;
    }

    int FluidInstance::emitBox(const PFrame &frame, const glm::vec3 size, const glm::vec3 velocity) {
        if (!finite(frame.position) || !finite(size) || !finite(velocity))
            throw std::invalid_argument("EmitBox needs a finite frame, size and velocity");
        const glm::vec3 extent = glm::abs(size);
        const glm::ivec3 cells = glm::max(glm::ivec3{glm::floor(extent / kSpacing)}, glm::ivec3{1});
        int added = 0;
        int left = room();
        for (int z = 0; z < cells.z && left > 0; ++z)
            for (int y = 0; y < cells.y && left > 0; ++y)
                for (int x = 0; x < cells.x && left > 0; ++x) {
                    const glm::vec3 local = (glm::vec3{x, y, z} + 0.5f) * kSpacing -
                                            glm::vec3{cells} * (0.5f * kSpacing);
                    push(frame.position + frame.rotation * local, velocity);
                    ++added;
                    --left;
                }
        return added;
    }

    int FluidInstance::emitSpray(const glm::vec3 origin, const glm::vec3 velocity, const float volume,
                                 const float spread, const float minDiameter, const float maxDiameter) {
        if (!finite(origin) || !finite(velocity))
            throw std::invalid_argument("EmitSpray needs a finite origin and velocity");
        if (!std::isfinite(volume) || volume < 0.0f)
            throw std::invalid_argument("EmitSpray needs a volume of 0 or more");
        if (!std::isfinite(minDiameter) || !std::isfinite(maxDiameter) || !(minDiameter > 0.0f) ||
            maxDiameter < minDiameter)
            throw std::invalid_argument("EmitSpray needs 0 < minDiameter <= maxDiameter");
        const float lo = std::clamp(minDiameter, 1.0e-4f, 0.02f);
        const float hi = std::clamp(maxDiameter, lo, 0.02f);
        const float cone = std::isfinite(spread) ? std::clamp(spread, 0.0f, std::numbers::pi_v<float>) : 0.0f;
        const float speed = glm::length(velocity);
        glm::vec3 axis{0.0f, 1.0f, 0.0f}, u, w;
        if (speed > 0.0f)
            axis = velocity / speed;
        across(axis, u, w);
        const float cosCone = std::cos(cone);
        // Every droplet of one emit leaves the same place: one group, so they
        // do not fuse back together at once.
        sprayGroup_ = (sprayGroup_ % 0xFFFFFEu) + 1u;
        const std::uint32_t group =
            ((static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(this) >> 4) * 2654435761u) ^ sprayGroup_) &
            0xFFFFFFu;
        double left = volume;
        int added = 0;
        while (left > 0.0 && added < kMaxSprayPerEmit) {
            float diameter = lo * std::pow(hi / lo, next(seed_));
            double drop = std::numbers::pi / 6.0 * diameter * diameter * diameter;
            if (drop > left) {
                // The last droplet takes what is left (if any of it shows).
                diameter = static_cast<float>(std::cbrt(6.0 * left / std::numbers::pi));
                if (diameter < 0.5f * lo)
                    break;
                drop = left;
            }
            left -= drop;
            glm::vec3 direction = axis;
            if (cone > 0.0f) {
                const float cosTheta = 1.0f - next(seed_) * (1.0f - cosCone);
                const float sinTheta = std::sqrt(std::max(0.0f, 1.0f - cosTheta * cosTheta));
                const float phi = 2.0f * std::numbers::pi_v<float> * next(seed_);
                direction = axis * cosTheta + (u * std::cos(phi) + w * std::sin(phi)) * sinTheta;
            }
            const float jitter = 0.7f + 0.45f * next(seed_);
            spray_.push_back(SprayPending{origin, direction * (speed * jitter), diameter, group | 1u});
            ++added;
        }
        lastSprayVolume_ = volume - std::max(left, 0.0);
        return added;
    }

    std::vector<FluidInstance::SprayPending> FluidInstance::takeSpray() {
        std::vector<SprayPending> taken;
        taken.swap(spray_);
        // Counted as in flight until a report says otherwise.
        sprayReported_ += static_cast<int>(taken.size());
        return taken;
    }

    void FluidInstance::clear() {
        spray_.clear();
        sprayReported_ = 0;
        pending_.clear();
        streams_.clear();
        carry_ = 0.0f;
        cleared_ = true;
        reported_ = 0;
        sinceReport_ = 0;
        wallRuns_.clear();
        threads_.clear();
        thinStreams_.clear();
        skinRuns_.clear();
        marks_.clear();
    }

    std::vector<FluidInstance::Pending> FluidInstance::takeEmitted() {
        std::vector<Pending> taken;
        taken.swap(pending_);
        return taken;
    }
}
