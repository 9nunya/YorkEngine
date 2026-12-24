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
        // The last rating of this machine's GPU, kept between runs so only the
        // first one measures and a preset never flips by a hair.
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
            return base.empty() ? base : base / "YorkEngine" / "gpu_rating_1.txt";
        }
    }

    render::GpuRating machineRating(const render::VisualEngine &visual) {
        render::GpuRating rating = visual.describeGpu();
        const std::filesystem::path file = gpuRatingFile();
        std::error_code error;
        if (!file.empty()) {
            std::ifstream in{file};
            std::string device;
            double passMs = 0.0;
            if (std::getline(in, device) && in >> passMs && device == rating.device && passMs > 0.0) {
                rating.passMs = passMs;
                return rating;
            }
        }
        rating = visual.rateGpu();
        if (!file.empty() && rating.passMs > 0.0) {
            std::filesystem::create_directories(file.parent_path(), error);
            if (!error)
                std::ofstream{file} << rating.device << '\n' << rating.passMs << '\n';
        }
        return rating;
    }
}
