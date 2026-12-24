#ifndef YORK_ENGINE_PHYSICS_DETAIL_SOLVER_OPTIONS_HXX
#define YORK_ENGINE_PHYSICS_DETAIL_SOLVER_OPTIONS_HXX

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace york::engine::physics {
    // Numerical alternatives to the shipping solver. All are off by default: the
    // default arithmetic is the exact baseline. Selected with the comma-separated
    // YORK_PHYSICS_EXPERIMENTS variable (parsed once when a Simulation is built) or
    // through SimulationSettings::experiments (the benchmark's --experiments).
    enum class SocketStrategy : std::uint8_t { Scalar, Triangular, Block, Tree };

    struct SolverOptions {
        // Linear rows: D = mu_a + mu_b + j_a.q_a + j_b.q_b from the lever arms already
        // formed for the row responses, and one reciprocal instead of a division per visit.
        bool reciprocal{false};
        // Friction reads the post-normal relative velocity as v + (K n) dlambda.
        bool contactResponse{false};
        // Motor drives solve (I + h c K) x = b by an LDL^T factorisation of the symmetric
        // 3x3 instead of forming its inverse; a failed pivot uses the ordinary inverse.
        bool motorLdlt{false};
        // Ball-socket limits: sin/cos of the bounds are cached per tick, and a confidently
        // interior swing or twist skips its atan2 (anything near a bound or the wrap uses
        // the original code).
        bool limitTest{false};
        SocketStrategy socket{SocketStrategy::Scalar};

        [[nodiscard]] bool any() const noexcept { return reciprocal || contactResponse || motorLdlt || limitTest || socket != SocketStrategy::Scalar; }
    };

    // Tokens: reciprocal, contact-response, motor-ldlt, limit-test, triangular, block (the last two are mutually
    // exclusive socket strategies). The remaining chapter-7 alternatives
    // (tree, anchors, drive-history,
    // local-frames, moments, live-inertia) are recognised but not implemented in this
    // build: asking for one throws instead of silently running the baseline.
    // Throws std::invalid_argument for an unknown or unimplemented token, a repeated
    // token, or more than one socket strategy.
    SolverOptions parseSolverOptions(std::string_view list);

    // What the experiments did, for the benchmark report.
    struct ExperimentCounters {
        std::atomic<std::uint64_t> reciprocalRows{};        // linear rows prepared with the reciprocal form
        std::atomic<std::uint64_t> reciprocalFallbacks{};   // rows left on the ordinary path
        std::atomic<std::uint64_t> responseFrictionSolves{}; // friction rows fed from the saved response
        std::atomic<std::uint64_t> swingTestsSkipped{};     // swing angles decided without atan2
        std::atomic<std::uint64_t> twistTestsSkipped{};     // twist angles decided without atan2
        std::atomic<std::uint64_t> limitTestFallbacks{};    // limit checks that ran the original code
        std::atomic<std::uint64_t> motorLdltSolves{};       // drive channels solved by LDL^T
        std::atomic<std::uint64_t> motorLdltFallbacks{};    // drive channels that used the ordinary inverse
        std::atomic<std::uint64_t> socketsPrepared{};       // ball sockets solved as one 3x3 block per visit
        std::atomic<std::uint64_t> socketFallbacks{};       // sockets left on scalar rows (degenerate pivot)
    };
    ExperimentCounters &experimentCounters() noexcept;
}

#endif
