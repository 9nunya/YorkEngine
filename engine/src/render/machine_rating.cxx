#include "engine/render/machine_rating.hxx"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "engine/platform/platform.hxx"
#include "render/visual_engine.hxx"

namespace york::engine {
    namespace {
        // The best rating of this machine's GPU so far, kept between runs. Only the
        // first few measure: one alone may have found the machine busy, hot or
        // on battery, and would hold it to a low preset for good.
        constexpr int kMeasuredRuns = 3;

        std::filesystem::path gpuRatingFile() {
#if defined(_WIN32)
            const char *local = std::getenv("LOCALAPPDATA");
            const std::filesystem::path base = local != nullptr ? std::filesystem::path{local} : std::filesystem::path{};
#elif defined(__APPLE__)
            const std::filesystem::path home = platform::homeDirectory();
            const std::filesystem::path base = home.empty() ? home : home / "Library" / "Caches";
#else
            const std::filesystem::path home = platform::homeDirectory();
            const std::filesystem::path base = home.empty() ? home : home / ".cache";
#endif
            return base.empty() ? base : base / "YorkEngine" / "gpu_rating_2.txt";
        }
    }

    render::GpuRating machineRating(const render::VisualEngine &visual) {
        render::GpuRating rating = visual.describeGpu();
        const std::filesystem::path file = gpuRatingFile();
        std::error_code error;
        double known = 0.0;
        int runs = 0;
        if (!file.empty()) {
            std::ifstream in{file};
            std::string device;
            if (!(std::getline(in, device) && in >> known >> runs && device == rating.device && known > 0.0)) {
                known = 0.0;
                runs = 0;
            }
        }
        if (runs < kMeasuredRuns) {
            rating = visual.rateGpu();
            ++runs;
        }
        const double measured = rating.passMs;
        // A hair faster is no reason for another preset.
        if (known > 0.0 && (measured <= 0.0 || measured > known * 0.9))
            rating.passMs = known;
        if (!file.empty() && rating.passMs > 0.0 && measured > 0.0) {
            std::filesystem::create_directories(file.parent_path(), error);
            if (!error)
                std::ofstream{file} << rating.device << '\n' << rating.passMs << ' ' << runs << '\n';
        }
        return rating;
    }
}
