#ifndef YORK_ENGINE_FLUID_SKIN_RUNS_HXX
#define YORK_ENGINE_FLUID_SKIN_RUNS_HXX

#include <cstdint>
#include <functional>
#include <vector>

#include <glm/glm.hpp>

#include "engine/render/mesh_part_instance.hxx"
#include "render/render_frame.hxx"

namespace york::engine::fluid {
    // Liquid running over skinned MeshParts: what a wound lets out does not
    // fall from it, it runs down the skin in a stream a few millimetres wide,
    // following the surface and the pose, leaves a wet trail, and where it can
    // go no lower (a fingertip, a chin, an elbow) gathers into a drop that
    // swells, stretches and falls. Trails are kept as places on the mesh, so
    // they move with it. Once dry a trail is painted into the part's stain
    // atlas and let go.
    class SkinRuns {
    public:
        static constexpr std::size_t kMaxRuns = 96;
        static constexpr std::size_t kMaxPlaces = 90; // of one run
        // A drop let go: where, how fast, how much, how far it had stretched.
        using Fall = std::function<void(glm::vec3 position, glm::vec3 velocity, float volume, float tail)>;
        struct Look {
            glm::vec3 color{0.2f, 0.01f, 0.01f};
            float residue{1.0f}, clot{0.0f}, dryRate{0.01f};
        };

        // `volume` m^3 let out at a place on the skin: into the run that starts there.
        void feed(MeshPartInstance &mesh, const MeshPartInstance::SkinPoint &at, float volume);
        // A drop that landed on the skin: it joins a run near it, or starts a
        // small one of its own when there is enough of it to run.
        void land(MeshPartInstance &mesh, const MeshPartInstance::SkinPoint &at, float volume);
        void step(float seconds, glm::vec3 gravity, const Look &look, const Fall &fall);
        void remove(const MeshPartInstance *mesh);
        void clear() { runs_.clear(); }
        [[nodiscard]] bool empty() const noexcept { return runs_.empty(); }
        [[nodiscard]] double volume() const noexcept;
        // The trails, and the drops hanging off them.
        void build(std::vector<render::FluidSegment> &trails, std::vector<render::FluidSegment> &threads);

    private:
        struct Place {
            MeshPartInstance::SkinPoint point;
            glm::vec3 position{0.0f}, normal{0.0f, 1.0f, 0.0f}; // as last posed
            float width{0.0f}; // half
            float film{0.0f};  // m
            float along{0.0f}; // m from the start
        };
        struct Run {
            MeshPartInstance *mesh{};
            MeshPartInstance::SkinPoint source, head;
            glm::vec3 way{0.0f, -1.0f, 0.0f};
            std::vector<Place> places;
            float volume{0.0f};  // at the head
            float size{1.0f};    // how wide this one runs
            float quiet{0.0f};   // s since it was fed
            float owed{0.0f};    // m walked since the last place
            float stuck{0.0f};   // s the head has not moved
            float hang{0.0f};    // m^3 in the drop hanging from it
            float held{0.0f};    // m its hanging drop has stretched
            int into{-1};        // the run it has joined, whose head takes what it is fed
            bool fed{false};     // by a wound, not by a drop that landed
            std::uint32_t seed{0};
        };
        [[nodiscard]] static float random(std::uint32_t &seed);
        Run *start(MeshPartInstance &mesh, const MeshPartInstance::SkinPoint &at, bool fed);
        std::vector<Run> runs_;
        std::uint32_t seed_{0x9e3779b9u};
    };
}

#endif // YORK_ENGINE_FLUID_SKIN_RUNS_HXX
