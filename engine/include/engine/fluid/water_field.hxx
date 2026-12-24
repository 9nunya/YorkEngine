#ifndef YORK_ENGINE_FLUID_WATER_FIELD_HXX
#define YORK_ENGINE_FLUID_WATER_FIELD_HXX

#include <array>
#include <cstdint>
#include <vector>

#include <glm/glm.hpp>

// The height field of a WaterBody (YorkFluid, P10): deep water as one depth
// per cell over a bed, flowing by the virtual-pipes shallow-water scheme
// (O'Brien & Hodgins 1995, Mei et al. 2007) with Manning friction, so a
// pond stays level, a disturbance travels at sqrt(g d), and a river fed at
// one end settles to its normal depth and carries what it is given.
//
// Why not the surface layer (fluid/surface_layer.hxx): that holds films a
// few millimetres deep in uint32 units of 1e-12 m^3 round the camera; deep
// water needs cells that hold metres of depth and a grid fixed to the
// water. The two share the convention that matters: volume is whole
// integer units (here kUnit = 1e-9 m^3 in int64), every transfer between
// cells is one integer subtracted from one and added to another, so the
// field conserves volume exactly; what comes in or goes out is counted in
// the ledger.
//
// Per fixed step: for every edge between two cells
//     dQ/dt = g A (H_a - H_b) / dx        (A: depth over the sill times width)
// damped by Manning friction g n^2 |u| / h^(4/3) (semi-implicit); each cell
// gives away at most what it holds; the flows are rounded to integer units
// (the rounding is carried, so slow flows keep their mean rate) and moved.
// Sides marked open let water out (or in) as if the field went on with the
// same bed slope and depth; the others are walls. A source cell adds a
// fixed flow rate.
//
// Pure data and arithmetic, no World or GPU: unit-testable alone.
namespace york::engine::fluid {
    struct WaterFieldSettings {
        int nx{64}, nz{64};
        float cell{1.0f};                 // m
        glm::vec2 origin{0.0f};           // world x, z of the corner of cell (0, 0)
        float gravity{9.81f};
        float manning{0.03f};             // s/m^(1/3): 0.025 clean channel, 0.035 a rough one, 0 none
        // Sides whose edge lets water through: -x, +x, -z, +z.
        std::array<bool, 4> open{false, false, false, false};
        // A depth under which a cell counts as dry (m).
        float dryDepth{1.0e-4f};
    };

    class WaterField {
    public:
        static constexpr double kUnit = 1.0e-9; // m^3 per volume unit
        static constexpr float kMaxStep = 1.0f / 60.0f;

        // `bed`: nx * nz heights, z rows of x columns. The water starts
        // still at `level` (cells whose bed is higher start dry).
        WaterField(const WaterFieldSettings &settings, std::vector<float> bed, float level);

        [[nodiscard]] const WaterFieldSettings &settings() const noexcept { return settings_; }

        // Adds water to the source cell holding world point (x, z), m^3/s
        // (negative drains). Replaces that cell's earlier rate.
        void setSource(float x, float z, float flowRate);
        // A source along a whole side (-x, +x, -z, +z index 0..3) totalling
        // `flowRate` m^3/s, shared evenly over its cells.
        void setSideSource(int side, float flowRate);

        // Advances by `seconds`, in steps of at most kMaxStep (and fewer
        // than the CFL limit allows; more are taken when the water is deep
        // and fast).
        void advance(float seconds);

        // Puts `volume` m^3 into (or, negative, takes from) the cell at
        // (x, z): the handoff to and from particles. Returns what was
        // actually moved (a cell cannot give more than it holds).
        double exchange(float x, float z, double volume);

        // ---- Queries (world x, z) -------------------------------------------
        [[nodiscard]] bool covers(float x, float z) const noexcept;
        // Depth of water (m), bilinear.
        [[nodiscard]] float depthAt(float x, float z) const noexcept;
        // Water surface height: bed + depth, bilinear over the cells that
        // hold water (a dry cell does not pull the surface down).
        [[nodiscard]] float levelAt(float x, float z) const noexcept;
        [[nodiscard]] float bedAt(float x, float z) const noexcept;
        // Depth-averaged velocity of the water at (x, z).
        [[nodiscard]] glm::vec2 velocityAt(float x, float z) const noexcept;

        // ---- Accounting ------------------------------------------------------
        // Water held now, m^3 (an exact sum of integers).
        [[nodiscard]] double volume() const noexcept;
        // What the sources added and the open sides let in (+) or out (-)
        // plus exchange(), m^3: volume() == initial + ledger() exactly.
        [[nodiscard]] double ledger() const noexcept { return static_cast<double>(ledger_) * kUnit; }
        [[nodiscard]] double initialVolume() const noexcept { return static_cast<double>(initial_) * kUnit; }
        [[nodiscard]] float maxDepth() const noexcept;
        // Net flow (m^3/s) across the line of edges between column i-1 and i
        // (positive toward +x), as of the last step.
        [[nodiscard]] double flowAcrossX(int i) const noexcept;
        [[nodiscard]] int cellIndex(int i, int j) const noexcept { return j * settings_.nx + i; }
        [[nodiscard]] float depthOfCell(int i, int j) const noexcept;

    private:
        void step(float dt);
        [[nodiscard]] float surface(int index) const noexcept {
            return bed_[static_cast<std::size_t>(index)] + depth(index);
        }
        [[nodiscard]] float depth(int index) const noexcept {
            return static_cast<float>(static_cast<double>(volume_[static_cast<std::size_t>(index)]) * kUnit /
                                      (static_cast<double>(settings_.cell) * settings_.cell));
        }

        WaterFieldSettings settings_;
        std::vector<float> bed_;
        std::vector<std::int64_t> volume_;
        // Flow m^3/s through each edge: qx[(nx+1) * j + i] between columns i-1 and i
        // (i = 0 and i = nx are the field's sides), qz[nx * k + i] between rows k-1 and k.
        std::vector<float> qx_, qz_;
        std::vector<float> carryX_, carryZ_;
        std::vector<float> source_;       // m^3/s per cell
        std::vector<float> sourceCarry_;
        std::int64_t ledger_{0};
        std::int64_t initial_{0};
        float pending_{0.0f};
    };
}

#endif // YORK_ENGINE_FLUID_WATER_FIELD_HXX
