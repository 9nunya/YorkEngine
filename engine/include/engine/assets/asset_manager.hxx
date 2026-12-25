#ifndef YORK_ENGINE_ASSETS_ASSET_MANAGER_HXX
#define YORK_ENGINE_ASSETS_ASSET_MANAGER_HXX

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace york::engine {
    enum class AssetKind : std::uint8_t { Model, Motion, Image };
    enum class AssetState : std::uint8_t {
        Unloaded,   // never asked for, or unloaded again
        Queued,     // waiting for a decode thread
        Decoding,   // being read and decoded off the main thread
        Decoded,    // CPU data ready; waiting for the GPU/main-thread step
        Ready,      // usable
        Failed,
    };

    [[nodiscard]] std::string_view assetKindName(AssetKind kind) noexcept;
    [[nodiscard]] std::string_view assetStateName(AssetState state) noexcept;

    // What a loaded asset keeps in memory.
    struct AssetMemory {
        std::uint64_t cpuBytes{};
        std::uint64_t gpuBytes{};
    };

    struct AssetInfo {
        std::string id;
        std::string name;   // what its file is called; may be empty
        AssetKind kind{AssetKind::Model};
        AssetState state{AssetState::Unloaded};
        std::uint64_t sourceBytes{};
        AssetMemory memory;
        std::string error;
        // While it loads: what is being done, and how much of the decoding is.
        std::string_view step;
        float progress{};
    };

    // Everything asked for so far and how far along it is, for loading screens.
    struct AssetLoading {
        std::size_t total{};
        std::size_t ready{};
        std::size_t failed{};
        std::size_t pending{};
        std::uint64_t bytesTotal{};
        std::uint64_t bytesDone{};
        double fraction{1.0};              // 0..1 by size
        std::vector<AssetInfo> current;    // being worked on now, the largest first
    };

    // A decode (or a failure) the owner of the scripts should hear about.
    struct AssetEvent {
        std::string id;
        bool ok{};
        std::string error;
    };

    // Tracks every asset's progress from "asked for" to "ready", decodes on a
    // pool of threads, and hands the GPU-touching half back to whichever thread
    // calls finalizeSome(). It knows nothing about meshes or sounds: the owner
    // supplies the two steps. Everything here is safe from any thread.
    class AssetManager {
    public:
        struct Job {
            std::string id;
            std::string name;
            AssetKind kind{AssetKind::Model};
            // For progress weighting only; 0 counts as a small file.
            std::uint64_t sourceBytes{};
            // Pool thread. CPU only: no GPU, no World, no Luau. Throws on failure.
            std::function<void()> decode;
            // finalizeSome()'s thread, before finalize; optional. The part of the
            // upload that can be spread over frames: does about that many
            // milliseconds of it, and returns true once none is left.
            std::function<bool(double budgetMilliseconds)> prepare;
            // finalizeSome()'s thread. Returns what the asset now keeps. May throw.
            std::function<AssetMemory()> finalize;
        };

        // threads == 0 decodes inside request(): deterministic, for tests and
        // headless runs.
        explicit AssetManager(unsigned threads);
        ~AssetManager();
        AssetManager(const AssetManager &) = delete;
        AssetManager &operator=(const AssetManager &) = delete;

        // False if the asset is already queued, loading or ready. A failed one
        // may be requested again.
        bool request(Job job);
        // Registers an asset that was loaded without the pool (a blocking load),
        // so it is listed and counted all the same.
        void adopt(std::string id, AssetKind kind, AssetMemory memory, std::uint64_t sourceBytes = 0);
        // The asset is gone: its entry is forgotten. False if it was not Ready or Failed.
        bool forget(std::string_view id);

        [[nodiscard]] AssetState state(std::string_view id) const;
        [[nodiscard]] std::optional<AssetInfo> info(std::string_view id) const;
        [[nodiscard]] std::vector<AssetInfo> list() const;

        // From a decode: what is being done to the asset and how much of all of
        // it there is behind it (0..1). `step` must be a literal.
        void report(std::string_view id, std::string_view step, float progress);
        [[nodiscard]] AssetLoading loading() const;

        // Blocks until `id` is no longer queued or decoding.
        void waitDecoded(std::string_view id);

        // Runs the finalize step of decoded assets until `budgetMilliseconds`
        // is spent (always at least one if any waits, or a part of one that
        // is prepared in parts). Returns how many were finished.
        std::size_t finalizeSome(double budgetMilliseconds);
        [[nodiscard]] bool hasDecoded() const;

        // Assets that became Ready or Failed since the last call, oldest first.
        [[nodiscard]] std::vector<AssetEvent> takeEvents();

        struct Progress {
            std::size_t total{};
            std::size_t ready{};
            std::size_t failed{};
            // 0..1, weighted by source size; a failed asset counts as done.
            double fraction{1.0};
            [[nodiscard]] bool done() const noexcept { return ready + failed >= total; }
        };
        [[nodiscard]] Progress progress(const std::vector<std::string> &ids) const;

        struct Totals {
            AssetMemory memory;
            std::size_t ready{};
            std::size_t pending{};
            std::size_t failed{};
        };
        [[nodiscard]] Totals totals() const;

    private:
        struct Entry {
            AssetInfo info;
            std::function<void()> decode;
            std::function<bool(double)> prepare;
            std::function<AssetMemory()> finalize;
        };

        void workerLoop();
        void decodeOne(const std::string &id);
        [[nodiscard]] static double weight(const Entry &entry) noexcept;
        // How much of it is done, 0..1.
        [[nodiscard]] static double share(const AssetInfo &info) noexcept;

        mutable std::mutex mutex_;
        std::condition_variable wake_;       // workers: work queued or stopping
        std::condition_variable settled_;    // waiters: an entry left Queued/Decoding
        std::map<std::string, Entry, std::less<>> entries_;
        std::deque<std::string> queue_;      // waiting for a decode thread
        std::deque<std::string> decoded_;    // waiting for finalizeSome
        std::vector<AssetEvent> events_;
        bool stopping_{false};
        std::vector<std::thread> workers_;
        bool inlineDecode_{false};
    };
}

#endif // YORK_ENGINE_ASSETS_ASSET_MANAGER_HXX
