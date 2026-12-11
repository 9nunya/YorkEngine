#ifndef YORK_ENGINE_PBR_MATERIAL_STORE_HXX
#define YORK_ENGINE_PBR_MATERIAL_STORE_HXX

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "render/render_frame.hxx"
#include "render/resource_id.hxx"
#include "render/visual_assets.hxx"
#include "types/scene_data.hxx"

namespace york::engine {
    // Photographic PBR materials that live on disk (assets/materials/<Name>/,
    // filled by tools/fetch_assets.py): albedo, normal, roughness, height, ao,
    // metalness as separate full-resolution JPEGs.
    //
    // Nothing is resident until a script names a material (part.Material =
    // "Brick"). It then streams: the id a part holds never changes, but the
    // textures behind it are re-sized to what the screen can actually show.
    // Each frame observe() measures, per material, the nearest surface using
    // it; update() turns that into texels-per-metre demand, picks a power-of-two
    // tier (256..source) and swaps a decoded-and-packed tier in behind the same
    // id on a background thread. Far or idle materials drop to small tiers; a
    // global GPU budget caps the total, shrinking the least-visible first.
    // The full-quality source stays on disk, so walking up to a wall pulls the
    // 4K tier back in.
    //
    // Packing (per tier): albedo -> base colour (sRGB); normal -> tangent +Y
    // with the HEIGHT field in alpha (parallax needs no extra sampler); orm ->
    // R occlusion, G roughness, B metalness; emission (sRGB, only when the
    // material.json gives an emission_strength) -> emissive.
    class PbrMaterialStore {
    public:
        // GPU access, supplied by the Engine so every call runs under its
        // gpuMutex_. The store never holds its own lock across these.
        struct GpuHooks {
            std::function<render::SceneAssetHandles(const types::VisualAssetBundle &)> upload;
            // Exchange two material slots' contents (ids stay put).
            std::function<void(render::MaterialId, render::MaterialId)> swap;
            // Free an upload once no in-flight frame can use it.
            std::function<void(render::SceneAssetHandles)> retire;
        };

        static constexpr std::uint32_t kMinTier = 256;
        static constexpr std::uint32_t kMaxTier = 8192;

        // ---- policy (pure; unit-tested without a GPU) ------------------------

        // Smallest power-of-two texture side that gives one texel per screen
        // pixel for a surface `distance` metres away whose texture repeats
        // every `tileMetres`. `pxPerMetreAtUnit` is viewport pixels spanned by
        // one metre at one metre from the camera. Clamped to [kMinTier, cap].
        [[nodiscard]] static std::uint32_t tierFor(float distance, float tileMetres, float pxPerMetreAtUnit,
                                                   std::uint32_t cap);

        // GPU bytes of one resident tier: albedo + orm + normal (RGBA8 each)
        // plus a full mip chain.
        [[nodiscard]] static std::uint64_t tierBytes(std::uint32_t tier) noexcept;

        struct TierRequest {
            std::uint32_t desired{kMinTier};  // what the screen asks for
            std::uint32_t ceiling{kMaxTier};  // source resolution
            float distance{std::numeric_limits<float>::infinity()};  // nearest use; inf = unseen
        };
        // Fits the requests into `budgetBytes`: starts from each desired tier
        // (clamped to its ceiling) and steps the least visible entry (farthest,
        // unseen = infinitely far; most bytes breaks ties) down one tier at a
        // time until the total fits or every entry is at its floor. Returns
        // one tier per request.
        [[nodiscard]] static std::vector<std::uint32_t> planTiers(std::span<const TierRequest> requests,
                                                                  std::uint64_t budgetBytes);

        // ---- lifecycle -------------------------------------------------------

        // Indexes every material directory under `root`: lists directories and
        // reads each small material.json, nothing else.
        void scan(const std::filesystem::path &root);
        void setGpu(GpuHooks hooks);
        // Highest tier a material may reach (default 4096; YORK_TEXTURE_MAX at
        // scan time overrides). Low-end hardware can lower it.
        void setMaxResolution(std::uint32_t texels) noexcept { maxResolution_ = texels; }
        [[nodiscard]] std::uint32_t maxResolution() const noexcept { return maxResolution_; }
        // Total GPU bytes the store may keep resident (default 1 GiB;
        // YORK_TEXTURE_BUDGET_MB at scan time overrides).
        void setBudgetBytes(std::uint64_t bytes) noexcept { budgetBytes_ = bytes; }
        [[nodiscard]] std::uint64_t budgetBytes() const noexcept { return budgetBytes_; }

        [[nodiscard]] bool has(std::string_view name) const;
        [[nodiscard]] std::vector<std::string> names() const;
        // The material's stable id, loading it at a small tier on first use
        // (blocks that caller only, not the renderer). nullopt if unknown or
        // unreadable (logged to stderr).
        [[nodiscard]] std::optional<render::MaterialId> resolve(std::string_view name);
        [[nodiscard]] std::optional<std::string_view> nameOf(render::MaterialId id) const;

        // Per frame, main thread: record the nearest use of every streamed
        // material among `items`. `pxPerMetreAtUnit` is the viewport height
        // in pixels * 0.5 * projection[1][1].
        void observe(std::span<const render::RenderItem> items, const glm::vec3 &cameraPosition,
                     float pxPerMetreAtUnit);
        // Per frame, main thread, after observe(): apply a finished decode,
        // and start the next tier change if one is due. `nowSeconds` is any
        // monotonic clock.
        void update(double nowSeconds);

        // Introspection for tests and the YORK_FRAME_TIMING report.
        [[nodiscard]] std::uint32_t residentTier(std::string_view name) const;
        [[nodiscard]] std::uint64_t residentBytes() const;
        [[nodiscard]] bool busy() const;  // a tier decode is in flight

        // Finds assets/: $YORK_ASSET_DIR, then ./assets and each parent of the
        // working directory, then the source tree the engine was built from.
        [[nodiscard]] static std::filesystem::path locateAssetRoot();

        // material.json's tuning fields (written by tools/fetch_assets.py).
        struct Tuning {
            float tileMetres{2.0f};    // real-world size of one texture repeat
            float heightMetres{0.0f};  // parallax relief depth
            float porosity{0.5f};      // how much rain darkens it
            // Multiplier on emission.jpg (lit windows); 0 ignores the map.
            float emissionStrength{0.0f};
        };
        // Reads a material.json's text; absent fields keep their defaults.
        [[nodiscard]] static Tuning parseTuning(const std::string &json);

    private:
        struct Built {
            types::VisualAssetBundle bundle;
            std::uint32_t sourceSide{};  // longest side of the full-quality albedo
            std::uint32_t tier{};
        };

        struct Entry {
            std::filesystem::path dir;
            Tuning tuning;

            std::optional<render::MaterialId> stable;  // the id parts hold
            render::SceneAssetHandles current;          // owns what `stable` draws with
            std::uint32_t tier{0};                      // resident side, 0 = none
            std::uint32_t sourceSide{kMaxTier};
            bool loading{false};  // first load in progress
            bool failed{false};

            // Demand seen since the last update().
            float nearest{std::numeric_limits<float>::infinity()};
            double lastSeen{-1.0e9};
            double belowSince{-1.0};   // when its target first dropped below `tier`
            double blockedUntil{-1.0}; // after a failed tier load, don't retry before this
            // What the screen last asked of it; held while it is briefly out
            // of view so turning around does not thrash the tiers.
            std::uint32_t needTier{kMinTier};
            float needDistance{std::numeric_limits<float>::infinity()};
        };
        using EntryMap = std::unordered_map<std::string, Entry>;

        struct Pending {
            std::string name;
            std::uint32_t tier{};
            std::future<Built> work;
        };

        [[nodiscard]] static Built build(const std::filesystem::path &dir, const std::string &name,
                                         std::uint32_t tier, const Tuning &tuning);
        // Uploads a decoded tier, swaps it in behind the entry's stable id and
        // retires the tier it replaces. Runs without mutex_ held.
        void finish(Pending &done, double now);

        mutable std::mutex mutex_;
        std::condition_variable loaded_;
        EntryMap entries_;
        // Stable id -> its entry. Filled during scan/first load only, so the
        // pointers (into entries_' nodes) stay valid.
        std::unordered_map<std::uint64_t, EntryMap::value_type *> byId_;
        float pxPerMetreAtUnit_{1000.0f};
        GpuHooks gpu_;
        std::optional<Pending> pending_;
        std::uint32_t maxResolution_{4096};
        std::uint64_t budgetBytes_{1024ull * 1024ull * 1024ull};
        double lastUpdate_{0.0};
    };
}

#endif // YORK_ENGINE_PBR_MATERIAL_STORE_HXX
