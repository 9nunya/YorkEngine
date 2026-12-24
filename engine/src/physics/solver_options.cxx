#include "engine/physics/detail/solver_options.hxx"

#include <array>
#include <stdexcept>

namespace york::engine::physics {
    namespace {
        constexpr std::array<std::string_view, 10> kUnimplemented{
            "tree",
            "anchors", "drive-history", "local-frames", "moments", "live-inertia"};
    }

    SolverOptions parseSolverOptions(const std::string_view list) {
        SolverOptions options;
        std::size_t start = 0;
        bool seenReciprocal = false, seenResponse = false;
        while (start <= list.size()) {
            std::size_t end = list.find(',', start);
            if (end == std::string_view::npos) end = list.size();
            const std::string_view token = list.substr(start, end - start);
            start = end + 1;
            if (token.empty()) {
                if (list.empty()) break;
                throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: empty token");
            }
            if (token == "reciprocal") {
                if (seenReciprocal) throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: repeated token 'reciprocal'");
                seenReciprocal = options.reciprocal = true;
            } else if (token == "contact-response") {
                if (seenResponse) throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: repeated token 'contact-response'");
                seenResponse = options.contactResponse = true;
            } else if (token == "limit-test") {
                if (options.limitTest) throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: repeated token 'limit-test'");
                options.limitTest = true;
            } else if (token == "motor-ldlt") {
                if (options.motorLdlt) throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: repeated token 'motor-ldlt'");
                options.motorLdlt = true;
            } else if (token == "triangular" || token == "block") {
                if (options.socket != SocketStrategy::Scalar)
                    throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: only one socket strategy may be selected");
                options.socket = token == "block" ? SocketStrategy::Block : SocketStrategy::Triangular;
            } else {
                for (const std::string_view known : kUnimplemented)
                    if (token == known)
                        throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: '" + std::string{token} +
                                                    "' is not implemented in this build");
                throw std::invalid_argument("YORK_PHYSICS_EXPERIMENTS: unknown token '" + std::string{token} + "'");
            }
        }
        return options;
    }

    ExperimentCounters &experimentCounters() noexcept {
        static ExperimentCounters counters;
        return counters;
    }
}
