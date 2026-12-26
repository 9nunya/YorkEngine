#ifndef YORK_ENGINE_FLUID_THREADS_HXX
#define YORK_ENGINE_FLUID_THREADS_HXX

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include <glm/glm.hpp>

#include "render/render_frame.hxx"

// Small amounts of liquid in the air: drips, leaks, thin streams, the
// ligaments a splash throws. The GPU solver's particles are 7.5 mm apart, so
// a little liquid in it is a few beads. Here it is threads: points in order,
// each carrying some of the volume, every one joined to the next by a neck
// as thick as the volume between them makes it. A thread that is stretched
// thins, breaks where it is weakest, and what is left draws itself together
// into drops, as surface tension does it.
//
// Pure data and arithmetic: what the threads strike is asked of the caller.
namespace york::engine::fluid {
    struct ThreadHit {
        float share{1.0f}; // of the way from `from` to `to`
        glm::vec3 position{0.0f};
        glm::vec3 normal{0.0f, 1.0f, 0.0f};
        std::uint64_t what{0}; // the caller's own
        bool takes{false}; // it takes all that reaches it (a skin, which runs it down itself)
    };
    struct ThreadLanding {
        ThreadHit hit;
        glm::vec3 velocity{0.0f};
        float volume{0.0f}; // m^3
        bool joined{false}; // more of its thread is coming behind it
    };

    class Threads {
    public:
        static constexpr std::size_t kMaxPoints = 6000;
        using Sweep = std::function<std::optional<ThreadHit>(glm::vec3 from, glm::vec3 to)>;

        // One drop of `volume` m^3; with `tail`, still drawn out behind it.
        void drop(glm::vec3 position, glm::vec3 velocity, float volume, float tail = 0.0f);
        // A stream: call every frame with the volume poured since the last
        // call. `id` (from the caller, not 0) keeps it one thread.
        void pour(std::uint64_t id, glm::vec3 origin, glm::vec3 velocity, float volume, float seconds,
                  glm::vec3 gravity);
        // Thrown out at once: ligaments, the faster end of each ahead.
        // A sheet: `volume` let out this frame all along the line from `a` to
        // `b`. It slides over what it lands on, leaves it where that turns
        // under, and falls as a curtain that narrows, tears and ends as threads.
        void sheet(std::uint64_t id, glm::vec3 a, glm::vec3 b, glm::vec3 velocity, float volume, float seconds, glm::vec3 gravity);
        void buildSheets(std::vector<render::FluidSheetVertex> &out) const;
        void splash(glm::vec3 origin, glm::vec3 velocity, float volume, float spread);
        void step(float seconds, glm::vec3 gravity, const Sweep &sweep, std::vector<ThreadLanding> &landings);
        void clear() { threads_.clear(); curtains_.clear(); points_ = 0; }

        [[nodiscard]] bool empty() const noexcept { return threads_.empty() && curtains_.empty(); }
        [[nodiscard]] std::size_t points() const noexcept { return points_; }
        [[nodiscard]] double volume() const noexcept;
        void build(std::vector<render::FluidSegment> &out) const;

    private:
        struct Point {
            glm::vec3 position{0.0f};
            glm::vec3 velocity{0.0f};
            float volume{0.0f};
            float shown{0.0f}; // the radius drawn, following the one it has
            float snap{0.0f};  // the link to the next point breaks this many radii long
            bool joined{false}; // to the next
        };
        struct Thread {
            std::uint64_t id{0}; // of the stream still pouring into it; 0 none
            float quiet{0.0f};   // s since it last poured
            float owed{0.0f};    // m^3 poured, not yet a point
            float phase{0.0f};   // of its slow sway and thickening
            std::vector<Point> points; // the first to leave first
        };
        [[nodiscard]] float random();
        [[nodiscard]] float snapLength();

        struct Knot {
            glm::vec3 position{0.0f}, velocity{0.0f};
            glm::vec3 surface{0.0f}; // the normal of what it slides on; 0 in the air
            float volume{0.0f};
            float depth{0.0f}; // m of liquid here
            float tear{0.0f};  // the depth at which it parts
            float rested{0.0f}; // s it has lain still
            bool alive{true};
            // Not liquid any more, but still where the sheet's outline is drawn
            // from: torn out of it (Torn) or come down (Landed); Gone, neither.
            enum class Was : std::uint8_t { Torn, Landed, Gone } was{Was::Torn};
        };
        struct Curtain {
            std::uint64_t id{0};
            float quiet{0.0f}, owed{0.0f}, phase{0.0f};
            std::size_t columns{0};
            std::vector<float> weak; // per column, 0 holds .. 1 parts early: what is left is strands
            std::vector<std::vector<Knot>> rows; // the first to leave first
        };
        void stepCurtains(float seconds, float dt, int steps, glm::vec3 gravity, const Sweep &sweep, std::vector<ThreadLanding> &landings);
        std::vector<Curtain> curtains_;
        std::vector<Thread> threads_;
        std::size_t points_{0};
        std::uint32_t seed_{0x6d2b79f5u};
    };

    // Where drops landed on the floor: marks of their own shape, as big as the
    // drop and its speed make them. The liquid itself goes to the surface
    // layer; its cells are too coarse to show a drop.
    class LandingMarks {
    public:
        static constexpr std::size_t kMax = 384;
        void add(glm::vec3 position, glm::vec3 normal, glm::vec3 velocity, float volume);
        void step(float seconds, float dryTime, bool residue);
        void clear() { marks_.clear(); }
        [[nodiscard]] bool empty() const noexcept { return marks_.empty(); }
        void build(std::vector<render::FluidStain> &out) const;

    private:
        struct Mark {
            glm::vec3 position{0.0f}, normal{0.0f, 1.0f, 0.0f}, along{1.0f, 0.0f, 0.0f};
            float volume{0.0f}, radius{0.0f}, target{0.0f}, elongation{1.0f}, splash{0.0f}, seed{0.0f}, age{0.0f}, dryness{0.0f};
        };
        std::vector<Mark> marks_;
        std::uint32_t seed_{0x1b873593u};
    };
}

#endif // YORK_ENGINE_FLUID_THREADS_HXX
