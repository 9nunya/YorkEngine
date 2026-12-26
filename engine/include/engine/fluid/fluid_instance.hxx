#ifndef YORK_ENGINE_FLUID_INSTANCE_HXX
#define YORK_ENGINE_FLUID_INSTANCE_HXX

#include <cstdint>
#include <string>
#include <utility>
#include <optional>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/event.hxx"
#include "engine/core/instance.hxx"
#include "engine/fluid/fluid_material.hxx"
#include "engine/fluid/fluid_skin_runs.hxx"
#include "engine/fluid/fluid_threads.hxx"
#include "engine/fluid/fluid_wall_runs.hxx"
#include "engine/math/pframe.hxx"

namespace york::engine {
    // Where a Fluid's liquid struck something (Impacted), one to two frames
    // after it happened (the GPU's report). `hit` is the Part, MeshPart or
    // Terrain it struck while that still exists, else null.
    struct FluidImpact {
        glm::vec3 position{0.0f};
        glm::vec3 normal{0.0f, 1.0f, 0.0f}; // out of the surface
        float speed{0.0f};                  // m/s into the surface
        float volume{0.0f};                 // m^3 of liquid that arrived
        Instance *hit{};
    };

    // A body of liquid in the World (YorkFluid): blood, a pour, a spill.
    // Every Fluid in a World is simulated together on the GPU by the
    // FluidSystem (MLS-MPM, fluid/mpm_solver.hxx), against the physics
    // bodies and the terrain near it, and drawn as one liquid surface. Its
    // Material (a FluidMaterial) says what it is; a World holds at most 15
    // Fluids with liquid in them.
    //
    // Liquid goes in with Emit (a blob or a spray), EmitStream (a coherent
    // jet poured over time) and EmitBox (a block at rest); it is particles
    // spaced kSpacing apart, the solver's resolution for every Fluid. Finer
    // than that, EmitSpray throws millimetre droplets (the solver's spray
    // tier): mist and arterial spray that fly with air drag, merge when they
    // meet, fall back into the liquid they land in and deposit (Impacted,
    // stains) where they strike a solid. With SprayBreakup on, fast drops of
    // the bulk that fly off on their own break up into such droplets. What it
    // strikes is reported by Impacted. Liquid that settles on fixed surfaces
    // (thinner than a particle) becomes the World's surface layer: pools and
    // films that run downhill, merge, soak in and evaporate; on walls, runs
    // that stream down to the floor. With Stains on, MeshParts it strikes
    // are stained in its colour and its pools leave a residue as they dry.
    // Without a GPU (a server with no device) emits are accepted and nothing
    // is simulated.
    class FluidInstance final : public Instance {
    public:
        // Metres between particles: the GPU solver's resolution (half its
        // 1.5 cm grid cell), the same for every Fluid.
        static constexpr float kSpacing = 0.0075f;
        static constexpr float kParticleVolume = kSpacing * kSpacing * kSpacing;
        static constexpr int kMaxParticlesLimit = 65536;

        explicit FluidInstance(std::string name = "Fluid");
        ~FluidInstance() override;

        // ---- Properties ------------------------------------------------------
        // The FluidMaterial it is made of; null uses its first FluidMaterial
        // child, else plain water.
        [[nodiscard]] FluidMaterialInstance *material() const noexcept { return material_; }
        void setMaterial(FluidMaterialInstance *material);
        // The material in effect (see material()); null for plain water.
        [[nodiscard]] const FluidMaterialInstance *effectiveMaterial() const;
        // Metres: the drawn radius of a particle at rest. Larger melts the
        // drops into one smooth surface; the simulation is unaffected.
        [[nodiscard]] float particleSize() const noexcept { return particleSize_; }
        void setParticleSize(float metres);
        // Particles it may hold; emits past it are dropped (checked against
        // the count the GPU last reported plus what was emitted since).
        [[nodiscard]] int maxParticles() const noexcept { return maxParticles_; }
        void setMaxParticles(int count);
        // Seconds a particle lives after it is emitted (0: until cleared or
        // it falls out of the world).
        [[nodiscard]] float lifetime() const noexcept { return lifetime_; }
        void setLifetime(float seconds);
        // Its drops darken the sun's nearest shadow cascades.
        [[nodiscard]] bool castShadows() const noexcept { return castShadows_; }
        void setCastShadows(bool value) { castShadows_ = value; }
        // What it strikes is stained: MeshParts (StainResolution above 0)
        // in its colour; its pools and wall runs leave a residue (and stain
        // grass) as they dry.
        [[nodiscard]] bool stainsEnabled() const noexcept { return stains_; }
        void setStainsEnabled(bool value) { stains_ = value; }
        // Seconds of motion a drop on its own is drawn swept along (motion
        // blur): fast drops become streaks.
        [[nodiscard]] float shutterTime() const noexcept { return shutterTime_; }
        void setShutterTime(float seconds);
        // Longest a drop is ever drawn, in its radii.
        [[nodiscard]] float maxStretch() const noexcept { return maxStretch_; }
        void setMaxStretch(float radii);
        // Fast drops that fly off on their own (a breaking jet, a splash
        // crown, a burst) break up into spray droplets of the same volume.
        [[nodiscard]] bool sprayBreakup() const noexcept { return sprayBreakup_; }
        void setSprayBreakup(bool value) { sprayBreakup_ = value; }

        // Little liquid is threads (fluid_threads.hxx) instead of the solver's
        // 7.5 mm particles: an Emit of at most kMostThreaded, an EmitStream
        // thinner than kThinStream. They stay joined as they fly, and cost
        // the GPU solver nothing. Off, everything goes to the solver.
        static constexpr float kMostThreaded = 6.0e-6f; // m^3
        static constexpr float kThinStream = 0.0045f;   // m, radius
        [[nodiscard]] bool threadsEnabled() const noexcept { return threadsOn_; }
        void setThreadsEnabled(bool value) { threadsOn_ = value; }

        // ---- Pouring ---------------------------------------------------------
        // `volume` m^3 thrown out of `origin` all at once, within `spread`
        // radians of `velocity`: ligaments that stretch, part and gather into
        // drops, as liquid struck out of something does.
        void splash(glm::vec3 origin, glm::vec3 velocity, float volume, float spread);
        // A wide thin flow: `flowRate` m^3/s for `seconds`, let out all along the
        // line from `a` to `b` at `velocity`. A sheet: it slides over curved
        // surfaces, falls off them as a curtain, narrows and tears into threads.
        void pour(glm::vec3 a, glm::vec3 b, glm::vec3 velocity, float flowRate, float seconds);
        // `volume` m^3 let out on a skinned MeshPart's surface at `vertex`: it
        // runs down the skin from there, follows the pose, leaves a trail, and
        // drips where it can go no lower. Call it every frame a wound bleeds.
        // False when the part has no such vertex.
        bool bleed(MeshPartInstance &mesh, std::uint32_t vertex, float volume);
        // `volume` m^3 of liquid at `origin` moving at `velocity`: a ball of
        // particles at the solver's spacing, each thrown within `spread`
        // radians of `velocity` (a cone; 0 keeps them together as one blob).
        // Volume smaller than a particle's carries over to the next Emit.
        // Returns the particles added.
        int emit(glm::vec3 origin, glm::vec3 velocity, float volume, float spread);
        // A coherent jet for `duration` seconds of simulated time: disks of
        // particles across `radius` (m), laid at the solver's spacing along
        // `velocity` as the stream moves, all with that velocity, so it is one
        // continuous stream that necks and breaks into drops only as the
        // physics makes it. `flowRate` (m^3/s) thins it below the full disk
        // (the flow is at most pi radius^2 |velocity|).
        void emitStream(glm::vec3 origin, glm::vec3 velocity, float radius, float flowRate, float duration);
        // A block filling the box `size` at `frame` (lattice-packed, at rest
        // density) moving at `velocity`. Returns the particles added.
        int emitBox(const PFrame &frame, glm::vec3 size, glm::vec3 velocity);
        // `volume` m^3 of spray: droplets minDiameter..maxDiameter across (m;
        // 0.3-3 mm by default, log-uniform, so most are small and most of
        // the volume is in the large ones) thrown from `origin` within
        // `spread` radians of `velocity`, each at 70-115% of its speed. At
        // most kMaxSprayPerEmit droplets. Returns the droplets added.
        static constexpr int kMaxSprayPerEmit = 32768;
        int emitSpray(glm::vec3 origin, glm::vec3 velocity, float volume, float spread, float minDiameter = 0.0003f,
                      float maxDiameter = 0.003f);
        // The volume the last emitSpray() actually made into droplets (m^3): less
        // than asked when kMaxSprayPerEmit droplets were not enough for it.
        [[nodiscard]] double lastSprayVolume() const noexcept { return lastSprayVolume_; }
        // Every particle, droplet and stream of it gone (next frame).
        void clear();
        // Spray droplets in flight, as last reported plus emitted since.
        [[nodiscard]] int sprayCount() const noexcept { return sprayReported_ + static_cast<int>(spray_.size()); }
        // Particles it holds, as last reported plus emitted since (one to
        // two frames late).
        [[nodiscard]] int particleCount() const noexcept { return reported_ + sinceReport_; }

        // The liquid striking something (see FluidImpact).
        Event<const FluidImpact &> Impacted;

        // ---- The FluidSystem's side ------------------------------------------
        struct Stream {
            glm::vec3 origin{0.0f};
            glm::vec3 velocity{0.0f};
            float remaining{0.0f};  // s
            float travelled{0.0f};  // m since the last layer
            std::vector<glm::vec3> layer; // one layer's offsets from the origin, across the jet
        };
        struct Pending {
            glm::vec3 position{0.0f};
            glm::vec3 velocity{0.0f};
        };
        struct SprayPending {
            glm::vec3 position{0.0f};
            glm::vec3 velocity{0.0f};
            float diameter{0.001f};
            std::uint32_t group{0}; // droplets of one EmitSpray: they never merge with each other
        };
        // Spray emitted since the last take.
        [[nodiscard]] std::vector<SprayPending> takeSpray();
        [[nodiscard]] bool sprayPending() const noexcept { return !spray_.empty(); }
        void setSprayReportedCount(int reported) noexcept { sprayReported_ = reported; }
        // Particles emitted since the last take, and whether it was cleared
        // first. Streams stay (streams()).
        [[nodiscard]] std::vector<Pending> takeEmitted();
        [[nodiscard]] int pendingCount() const noexcept { return static_cast<int>(pending_.size()); }
        [[nodiscard]] bool clearPending() const noexcept { return cleared_; }
        [[nodiscard]] bool takeCleared() noexcept { return std::exchange(cleared_, false); }
        [[nodiscard]] std::vector<Stream> &streams() noexcept { return streams_; }
        // Room left under MaxParticles (what streams may still add).
        [[nodiscard]] int room() const noexcept;
        // Adds particles a stream laid (counted like an emit).
        void addStreamed(int count) noexcept { sinceReport_ += count; }
        // The count as of the GPU's last report, and what was emitted after it.
        void setReportedCount(int reported, int sinceReport) noexcept {
            reported_ = reported;
            sinceReport_ = sinceReport;
        }
        // Its liquid on walls (the surface layer holds the rest).
        [[nodiscard]] fluid::WallRuns &wallRuns() noexcept { return wallRuns_; }
        [[nodiscard]] const fluid::WallRuns &wallRuns() const noexcept { return wallRuns_; }
        [[nodiscard]] fluid::Threads &threads() noexcept { return threads_; }
        [[nodiscard]] fluid::SkinRuns &skinRuns() noexcept { return skinRuns_; }
        [[nodiscard]] fluid::LandingMarks &marks() noexcept { return marks_; }
        // Advances the streams that are threads.
        void pourThreads(float seconds, glm::vec3 gravity);
        // Drawn or moving without the solver.
        [[nodiscard]] bool threadsBusy() const noexcept {
            return !threads_.empty() || !skinRuns_.empty() || !thinStreams_.empty();
        }

    private:
        double lastSprayVolume_{0.0};
        void push(glm::vec3 position, glm::vec3 velocity);

        FluidMaterialInstance *material_{};
        Event<Instance *>::Connection materialGone_;
        float particleSize_{0.0065f};
        int maxParticles_{16384};
        float lifetime_{0.0f};
        bool castShadows_{false};
        bool stains_{true};
        float shutterTime_{1.0f / 120.0f};
        float maxStretch_{12.0f};
        bool sprayBreakup_{true};
        std::vector<SprayPending> spray_;
        int sprayReported_{0};
        std::uint32_t sprayGroup_{0};
        float carry_{0.0f};
        std::uint32_t seed_{0x9e3779b9u};
        std::vector<Pending> pending_;
        bool cleared_{false};
        std::vector<Stream> streams_;
        int reported_{0};
        int sinceReport_{0};
        fluid::WallRuns wallRuns_;
        bool threadsOn_{true};
        fluid::Threads threads_;
        fluid::SkinRuns skinRuns_;
        fluid::LandingMarks marks_;
        struct ThinStream {
            std::uint64_t id{0};
            glm::vec3 origin{0.0f}, velocity{0.0f};
            float flowRate{0.0f}, remaining{0.0f};
            std::optional<glm::vec3> far; // a sheet's other end
        };
        std::vector<ThinStream> thinStreams_;
        std::uint64_t streamId_{0};
    };
}

#endif // YORK_ENGINE_FLUID_INSTANCE_HXX
