// Feature switches for the shared physics benchmark harness. The frozen
// reference build ships a copy of this header with every switch off, so one
// harness source measures both sides of a comparison.
#ifndef YORK_TESTS_BENCH_FEATURES_HXX
#define YORK_TESTS_BENCH_FEATURES_HXX

#include "engine/physics/detail/hull_cache.hxx"
#include "engine/physics/detail/solver_options.hxx"
#include <string>
#define YORK_BENCH_HAS_COUNTERS 1
#define YORK_BENCH_HAS_EXPERIMENTS 1
inline std::string yorkBenchCounterReport() {
    auto &c = york::engine::physics::detail::hullCounters();
    return "exactHullTests=" + std::to_string(c.exactHullTests.load()) + " pruned=" + std::to_string(c.prunedHullTests.load()) +
           " tripleClassifications=" + std::to_string(c.tripleClassifications.load()) +
           " cooks=" + std::to_string(c.cooks.load()) + " fallbacks=" + std::to_string(c.fallbacks.load());
}
inline std::string yorkBenchExperimentReport() {
    auto &e = york::engine::physics::experimentCounters();
    return "reciprocalRows=" + std::to_string(e.reciprocalRows.load()) + " reciprocalFallbacks=" +
           std::to_string(e.reciprocalFallbacks.load()) + " responseFrictionSolves=" + std::to_string(e.responseFrictionSolves.load()) +
           " swingSkips=" + std::to_string(e.swingTestsSkipped.load()) + " twistSkips=" + std::to_string(e.twistTestsSkipped.load()) +
           " limitFallbacks=" + std::to_string(e.limitTestFallbacks.load()) + " motorLdltSolves=" + std::to_string(e.motorLdltSolves.load()) + " motorLdltFallbacks=" + std::to_string(e.motorLdltFallbacks.load()) +
           " socketsPrepared=" + std::to_string(e.socketsPrepared.load()) + " socketFallbacks=" + std::to_string(e.socketFallbacks.load());
}
#define YORK_BENCH_COUNTER_REPORT yorkBenchCounterReport()

#endif
