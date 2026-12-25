#include "editor/runtime_bundle.hxx"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "editor/app_bundle.hxx"
#include "editor/run_tool.hxx"
#include "engine/pack/game_pack.hxx"
#include "engine/platform/platform.hxx"

namespace york::editor {
    namespace {
        namespace fs = std::filesystem;

        std::atomic<const std::byte *> bundleData{nullptr};
        std::atomic<std::size_t> bundleSize{0};

        fs::path environmentPath(const char *name) {
            const char *value = std::getenv(name);
            return value != nullptr && *value != '\0' ? fs::path{value} : fs::path{};
        }

        fs::path cacheRoot() {
#if defined(_WIN32)
            if (const fs::path local = environmentPath("LOCALAPPDATA"); !local.empty())
                return local / "York" / "Cache";
#elif defined(__APPLE__)
            if (const fs::path home = environmentPath("HOME"); !home.empty())
                return home / "Library" / "Caches" / "York";
#else
            if (const fs::path xdg = environmentPath("XDG_CACHE_HOME"); !xdg.empty())
                return xdg / "york";
            if (const fs::path home = environmentPath("HOME"); !home.empty())
                return home / ".cache" / "york";
#endif
            return fs::temp_directory_path() / "york-cache";
        }

        std::string contentKey(const std::span<const std::byte> bytes) {
            std::uint64_t hash = 14695981039346656037ull;
            for (const std::byte b : bytes) hash = (hash ^ static_cast<std::uint8_t>(b)) * 1099511628211ull;
            std::ostringstream text;
            text << std::hex << hash << '-' << std::dec << bytes.size();
            return text.str();
        }

        constexpr std::string_view kCompleteMarker = ".complete";

        // Unpacks into a private folder, then renames it into place, so a
        // concurrent york (or a crash halfway) never sees a partial runtime.
        fs::path unpack(const std::span<const std::byte> bytes, const std::string &folder) {
            const fs::path root = cacheRoot();
            const fs::path target = root / folder;
            std::error_code error;
            if (fs::is_regular_file(target / kCompleteMarker, error))
                return target;
            fs::create_directories(root, error);
            if (error)
                throw std::runtime_error("cannot create " + root.string() + ": " + error.message());

            const auto pack = engine::pack::GamePack::decode(
                std::string_view{reinterpret_cast<const char *>(bytes.data()), bytes.size()});
            std::random_device entropy;
            const fs::path staging = root / (".unpack-" + std::to_string(entropy()));
            fs::remove_all(staging, error);
            for (const std::string &name : pack.names()) {
                const std::string data = pack.read(name).value();
                const fs::path file = staging / fs::path{name};
                for (const fs::path &part : fs::path{name})
                    if (part == ".." || part.is_absolute())
                        throw std::runtime_error("the runtime bundle holds a bad path: " + name);
                fs::create_directories(file.parent_path());
                std::ofstream stream{file, std::ios::binary};
                stream.write(data.data(), static_cast<std::streamsize>(data.size()));
                if (!stream)
                    throw std::runtime_error("cannot write " + file.string());
                stream.close();
                if (name.starts_with("york-player"))
                    fs::permissions(file, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                                    fs::perm_options::add, error);
            }
            std::ofstream{staging / kCompleteMarker} << "ok\n";
            fs::rename(staging, target, error);
            if (error) {
                // Someone else unpacked the same bundle first: use theirs.
                std::error_code ignored;
                fs::remove_all(staging, ignored);
                if (fs::is_regular_file(target / kCompleteMarker, ignored))
                    return target;
                throw std::runtime_error("cannot move the runtime into " + target.string() + ": " + error.message());
            }
            return target;
        }
    }

    void setEmbeddedRuntimeBundle(const std::span<const std::byte> bundle) noexcept {
        bundleSize.store(bundle.size());
        bundleData.store(bundle.empty() ? nullptr : bundle.data());
    }

    bool hasEmbeddedRuntimeBundle() noexcept {
        return bundleData.load() != nullptr && bundleSize.load() > 0;
    }

    std::optional<fs::path> runtimeBundleDirectory(std::string *error) {
        static std::mutex mutex;
        static std::optional<fs::path> unpacked;
        static std::string failure;
        const std::scoped_lock lock{mutex};
        if (!unpacked && failure.empty() && hasEmbeddedRuntimeBundle()) {
            try {
                const std::span bytes{bundleData.load(), bundleSize.load()};
                unpacked = unpack(bytes, "runtime-" + contentKey(bytes));
            } catch (const std::exception &problem) {
                failure = problem.what();
            }
        }
        if (!unpacked && error != nullptr)
            *error = hasEmbeddedRuntimeBundle() ? failure : "this binary carries no runtime bundle";
        return unpacked;
    }

    fs::path playerDirectory(const std::string &platform) {
        const std::string version = YORK_VERSION;
        const std::string name = "york-player-" + version + "-" + platform + ".ypak";
        const char *configured = std::getenv("YORK_PLAYERS");
        const bool own = configured == nullptr || *configured == '\0';
        const std::string source = own ? std::string{YORK_RELEASES_URL} + "/v" + version : std::string{configured};

        std::error_code error;
        const fs::path folder = "player-" + version + "-" + platform;
        if (own && fs::is_regular_file(cacheRoot() / folder / kCompleteMarker, error))
            return cacheRoot() / folder;

        const auto fetch = [&](const std::string &file) -> std::string {
            fs::path local = fs::path{source} / file;
            const bool remote = source.starts_with("https://") || source.starts_with("http://");
            if (remote) {
                fs::create_directories(cacheRoot(), error);
                std::random_device entropy;
                local = cacheRoot() / (".download-" + std::to_string(entropy()));
                // curl comes with macOS, Windows 10 and later, and nearly every Linux.
                const ToolResult result = runTool({"curl", "--fail", "--location", "--silent", "--show-error", "--retry", "3",
                                                   "--output", local.string(), source + "/" + file});
                if (result.status != 0) {
                    fs::remove(local, error);
                    throw std::runtime_error("cannot download " + source + "/" + file + ": " + result.output);
                }
            }
            std::ifstream stream{local, std::ios::binary};
            std::string data{std::istreambuf_iterator<char>{stream}, {}};
            const bool read = static_cast<bool>(stream) || !data.empty();
            stream.close();
            if (remote) fs::remove(local, error);
            if (!read) throw std::runtime_error("cannot read " + local.string());
            return data;
        };
        const std::string sums = fetch("SHA256SUMS");
        const std::string data = fetch(name);
        std::istringstream lines{sums};
        std::string digest, listed;
        bool known = false;
        while (lines >> digest >> listed)
            if ((listed.starts_with('*') ? listed.substr(1) : listed) == name) {
                known = true;
                if (digest != sha256Hex(data)) throw std::runtime_error(name + " does not match its checksum in SHA256SUMS");
            }
        if (!known) throw std::runtime_error("SHA256SUMS does not list " + name);
        const std::span bytes{reinterpret_cast<const std::byte *>(data.data()), data.size()};
        return unpack(bytes, own ? folder.string() : folder.string() + "-" + contentKey(bytes));
    }

    void useBundledVulkan() {
#if defined(__APPLE__)
        if (!environmentPath("YORK_VULKAN_LOADER").empty())
            return;
        std::error_code error;
        if (const auto bundle = runtimeBundleDirectory())
            if (const fs::path library = *bundle / "vulkan" / "libMoltenVK.dylib"; fs::is_regular_file(library, error)) {
                engine::platform::setEnvironment("YORK_VULKAN_LOADER", library.string());
                // Errors only: MoltenVK otherwise lists the whole device at startup.
                if (environmentPath("MVK_CONFIG_LOG_LEVEL").empty())
                    engine::platform::setEnvironment("MVK_CONFIG_LOG_LEVEL", "1");
            }
#endif
    }
}
