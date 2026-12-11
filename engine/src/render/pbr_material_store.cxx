#include "engine/render/pbr_material_store.hxx"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <system_error>

#include "assets/image_decode.hxx"

namespace york::engine {
    namespace fs = std::filesystem;

    namespace {
        // A tier change that shrinks a material waits this long first, and an
        // unseen material keeps its last tier this long, so looking away and
        // back does not decode the same JPEGs again.
        constexpr double kDowngradeDelay = 2.0;
        constexpr double kIdleSeconds = 8.0;
        constexpr double kRetryAfterFailure = 30.0;
        // First load is small (and fast); the screen's demand raises it.
        constexpr std::uint32_t kFirstTier = 512;

        [[nodiscard]] std::vector<std::uint8_t> readFile(const fs::path &path) {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return {};
            return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }

        // material.json is flat enough that pulling `"key": number` out of the
        // text is all the parsing it needs; the fetch tool writes it.
        [[nodiscard]] std::optional<float> numberField(const std::string &text, const std::string &key) {
            const std::string needle = "\"" + key + "\"";
            const std::size_t at = text.find(needle);
            if (at == std::string::npos)
                return std::nullopt;
            const std::size_t colon = text.find(':', at + needle.size());
            if (colon == std::string::npos)
                return std::nullopt;
            const char *begin = text.c_str() + colon + 1;
            char *end = nullptr;
            const float value = std::strtof(begin, &end);
            if (end == begin)
                return std::nullopt;
            return value;
        }

        // Averages 2x2 blocks until the longest side fits `cap`.
        void clampResolution(types::ImageData &image, const std::uint32_t cap) {
            while (std::max(image.width, image.height) > cap && image.width >= 2 && image.height >= 2) {
                const std::uint32_t w = image.width / 2;
                const std::uint32_t h = image.height / 2;
                std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4u);
                for (std::uint32_t y = 0; y < h; ++y) {
                    const std::uint8_t *row0 = &image.rgbaPixels[(static_cast<std::size_t>(2 * y) * image.width) * 4u];
                    const std::uint8_t *row1 = row0 + static_cast<std::size_t>(image.width) * 4u;
                    std::uint8_t *dst = &out[static_cast<std::size_t>(y) * w * 4u];
                    for (std::uint32_t x = 0; x < w; ++x) {
                        for (std::uint32_t c = 0; c < 4; ++c) {
                            const std::uint32_t sum = row0[(2 * x) * 4u + c] + row0[(2 * x + 1) * 4u + c] +
                                                      row1[(2 * x) * 4u + c] + row1[(2 * x + 1) * 4u + c];
                            dst[x * 4u + c] = static_cast<std::uint8_t>((sum + 2u) / 4u);
                        }
                    }
                }
                image.width = w;
                image.height = h;
                image.rgbaPixels = std::move(out);
            }
        }

        // One channel of `image`, read at (x, y) of a w x h grid (nearest), so
        // a map authored at another size still lines up with the albedo.
        [[nodiscard]] std::uint8_t channelAt(const types::ImageData &image, const std::uint32_t w,
                                             const std::uint32_t h, const std::uint32_t x,
                                             const std::uint32_t y, const std::uint32_t channel) {
            const std::uint32_t sx = image.width == w ? x : static_cast<std::uint32_t>(
                static_cast<std::uint64_t>(x) * image.width / w);
            const std::uint32_t sy = image.height == h ? y : static_cast<std::uint32_t>(
                static_cast<std::uint64_t>(y) * image.height / h);
            return image.rgbaPixels[(static_cast<std::size_t>(sy) * image.width + sx) * 4u + channel];
        }

        [[nodiscard]] bool valid(const types::ImageData &image) {
            return image.width > 0 && image.height > 0 &&
                   image.rgbaPixels.size() == static_cast<std::size_t>(image.width) * image.height * 4u;
        }

        struct Decoded {
            types::ImageData image;
            std::uint32_t sourceSide{};  // longest side before any size cap
        };

        [[nodiscard]] Decoded decodeCapped(const fs::path &path, const char *name, const std::uint32_t cap) {
            const auto bytes = readFile(path);
            if (bytes.empty())
                return {};
            Decoded out;
            out.image = assets::decodeImage(name, "image/jpeg", bytes);
            out.sourceSide = std::max(out.image.width, out.image.height);
            clampResolution(out.image, cap);
            return out;
        }
    }

    // ---- policy -------------------------------------------------------------

    std::uint32_t PbrMaterialStore::tierFor(const float distance, const float tileMetres,
                                            const float pxPerMetreAtUnit, const std::uint32_t cap) {
        const std::uint32_t top = std::clamp(cap, kMinTier, kMaxTier);
        if (!std::isfinite(distance) || !(pxPerMetreAtUnit > 0.0f))
            return kMinTier;
        // Pixels the surface's one texture repeat covers on screen at this
        // distance: one texel per pixel is the sharpest the display can show.
        const float needed = pxPerMetreAtUnit * std::max(tileMetres, 0.01f) / std::max(distance, 0.05f);
        std::uint32_t tier = kMinTier;
        while (static_cast<float>(tier) < needed && tier < top)
            tier *= 2u;
        return std::min(tier, top);
    }

    PbrMaterialStore::Tuning PbrMaterialStore::parseTuning(const std::string &json) {
        Tuning tuning;
        tuning.tileMetres = std::max(numberField(json, "tile_metres").value_or(2.0f), 0.0f);
        tuning.heightMetres = std::clamp(numberField(json, "height_metres").value_or(0.0f), 0.0f, 0.5f);
        tuning.porosity = std::clamp(numberField(json, "porosity").value_or(0.5f), 0.0f, 1.0f);
        tuning.emissionStrength = std::clamp(numberField(json, "emission_strength").value_or(0.0f), 0.0f, 1000.0f);
        return tuning;
    }

    std::uint64_t PbrMaterialStore::tierBytes(const std::uint32_t tier) noexcept {
        // 3 RGBA8 images (4 B/texel each) with a mip chain (x 4/3).
        return static_cast<std::uint64_t>(tier) * tier * 16ull;
    }

    std::vector<std::uint32_t> PbrMaterialStore::planTiers(const std::span<const TierRequest> requests,
                                                           const std::uint64_t budgetBytes) {
        const std::size_t n = requests.size();
        std::vector<std::uint32_t> tiers(n);
        std::vector<std::uint32_t> floors(n);
        std::uint64_t total = 0;
        for (std::size_t i = 0; i < n; ++i) {
            floors[i] = std::min(kMinTier, requests[i].ceiling);
            tiers[i] = std::max(std::min(requests[i].desired, requests[i].ceiling), floors[i]);
            total += tierBytes(tiers[i]);
        }
        while (total > budgetBytes) {
            // Shrink the least visible first: the farthest (unseen counts as
            // infinitely far) that is still above its floor; among equals the
            // one holding the most memory.
            std::size_t best = n;
            double bestDistance = -1.0;
            std::uint64_t bestBytes = 0;
            for (std::size_t i = 0; i < n; ++i) {
                if (tiers[i] <= floors[i])
                    continue;
                const double distance = std::isfinite(requests[i].distance) ? requests[i].distance : 1.0e9;
                const std::uint64_t bytes = tierBytes(tiers[i]);
                if (distance > bestDistance || (distance == bestDistance && bytes > bestBytes)) {
                    bestDistance = distance;
                    bestBytes = bytes;
                    best = i;
                }
            }
            if (best == n)
                break;  // everything is at its floor; the budget cannot be met
            total -= tierBytes(tiers[best]);
            tiers[best] = std::max(tiers[best] / 2u, floors[best]);
            total += tierBytes(tiers[best]);
        }
        return tiers;
    }

    // ---- discovery ----------------------------------------------------------

    fs::path PbrMaterialStore::locateAssetRoot() {
        std::error_code ec;
        if (const char *env = std::getenv("YORK_ASSET_DIR"); env != nullptr && env[0] != '\0') {
            if (fs::is_directory(fs::path(env) / "materials", ec))
                return fs::path(env);
        }
        fs::path dir = fs::current_path(ec);
        for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
            if (fs::is_directory(dir / "assets" / "materials", ec))
                return dir / "assets";
            const fs::path parent = dir.parent_path();
            if (parent == dir)
                break;
            dir = parent;
        }
#ifdef YORK_SOURCE_ASSET_DIR
        if (fs::is_directory(fs::path(YORK_SOURCE_ASSET_DIR) / "materials", ec))
            return fs::path(YORK_SOURCE_ASSET_DIR);
#endif
        return {};
    }

    void PbrMaterialStore::scan(const fs::path &root) {
        std::scoped_lock lock(mutex_);
        entries_.clear();
        byId_.clear();
        pending_.reset();
        std::error_code ec;
        const fs::path materials = root / "materials";
        if (fs::is_directory(materials, ec)) {
            for (const auto &item : fs::directory_iterator(materials, ec)) {
                if (!item.is_directory(ec))
                    continue;
                const fs::path &dir = item.path();
                // material.json is written last by the fetch tool, so its
                // absence means a half-downloaded set.
                if (!fs::exists(dir / "material.json", ec) || !fs::exists(dir / "albedo.jpg", ec) ||
                    !fs::exists(dir / "normal.jpg", ec))
                    continue;
                Entry entry;
                entry.dir = dir;
                const auto bytes = readFile(dir / "material.json");
                entry.tuning = parseTuning(std::string(bytes.begin(), bytes.end()));
                entries_.emplace(dir.filename().string(), std::move(entry));
            }
        }
        if (const char *cap = std::getenv("YORK_TEXTURE_MAX"); cap != nullptr) {
            const long value = std::strtol(cap, nullptr, 10);
            if (value >= static_cast<long>(kMinTier))
                maxResolution_ = static_cast<std::uint32_t>(value);
        }
        if (const char *budget = std::getenv("YORK_TEXTURE_BUDGET_MB"); budget != nullptr) {
            const long value = std::strtol(budget, nullptr, 10);
            if (value > 0)
                budgetBytes_ = static_cast<std::uint64_t>(value) * 1024ull * 1024ull;
        }
    }

    void PbrMaterialStore::setGpu(GpuHooks hooks) {
        std::scoped_lock lock(mutex_);
        gpu_ = std::move(hooks);
    }

    bool PbrMaterialStore::has(const std::string_view name) const {
        std::scoped_lock lock(mutex_);
        return entries_.find(std::string(name)) != entries_.end();
    }

    std::vector<std::string> PbrMaterialStore::names() const {
        std::scoped_lock lock(mutex_);
        std::vector<std::string> out;
        out.reserve(entries_.size());
        for (const auto &[name, entry] : entries_)
            out.push_back(name);
        std::sort(out.begin(), out.end());
        return out;
    }

    std::optional<std::string_view> PbrMaterialStore::nameOf(const render::MaterialId id) const {
        std::scoped_lock lock(mutex_);
        const auto found = byId_.find(id.value);
        if (found == byId_.end())
            return std::nullopt;
        return std::string_view{found->second->first};
    }

    std::uint32_t PbrMaterialStore::residentTier(const std::string_view name) const {
        std::scoped_lock lock(mutex_);
        const auto found = entries_.find(std::string(name));
        return found == entries_.end() ? 0u : found->second.tier;
    }

    std::uint64_t PbrMaterialStore::residentBytes() const {
        std::scoped_lock lock(mutex_);
        std::uint64_t total = 0;
        for (const auto &[name, entry] : entries_)
            if (entry.tier != 0)
                total += tierBytes(entry.tier);
        return total;
    }

    bool PbrMaterialStore::busy() const {
        std::scoped_lock lock(mutex_);
        return pending_.has_value();
    }

    // ---- decoding -----------------------------------------------------------

    PbrMaterialStore::Built PbrMaterialStore::build(const fs::path &dir, const std::string &name,
                                                    const std::uint32_t tier, const Tuning &tuning) {
        // The JPEGs decode side by side; each is box-filtered to the tier
        // right away so the transient stays one full-size image per worker.
        const auto decode = [&](const char *file) {
            return std::async(std::launch::async, [dir, file, tier] { return decodeCapped(dir / file, file, tier); });
        };
        auto albedoF = decode("albedo.jpg");
        auto normalF = decode("normal.jpg");
        auto roughF = decode("roughness.jpg");
        auto aoF = decode("ao.jpg");
        auto metalF = decode("metalness.jpg");
        auto heightF = decode("height.jpg");
        // Emission is only read when the material asks it to glow.
        std::optional<std::future<Decoded>> emissionF;
        if (tuning.emissionStrength > 0.0f && fs::exists(dir / "emission.jpg"))
            emissionF = decode("emission.jpg");

        Decoded albedoD = albedoF.get();
        types::ImageData albedo = std::move(albedoD.image);
        types::ImageData normal = normalF.get().image;
        types::ImageData rough = roughF.get().image;
        types::ImageData ao = aoF.get().image;
        types::ImageData metal = metalF.get().image;
        types::ImageData height = heightF.get().image;
        types::ImageData emission = emissionF ? emissionF->get().image : types::ImageData{};
        if (!valid(albedo) || !valid(normal))
            throw std::runtime_error("material '" + name + "' is missing a readable albedo or normal map");

        const std::uint32_t w = albedo.width;
        const std::uint32_t h = albedo.height;
        const bool hasHeight = valid(height);

        // Packed occlusion/roughness/metalness. A missing map gets a neutral
        // value: fully lit, mid-rough, dielectric.
        types::ImageData orm;
        orm.name = name + "_orm";
        orm.mimeType = "image/raw";
        orm.width = w;
        orm.height = h;
        orm.rgbaPixels.resize(static_cast<std::size_t>(w) * h * 4u);
        const bool hasAo = valid(ao), hasRough = valid(rough), hasMetal = valid(metal);
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::size_t px = (static_cast<std::size_t>(y) * w + x) * 4u;
                orm.rgbaPixels[px + 0] = hasAo ? channelAt(ao, w, h, x, y, 0) : 255u;
                orm.rgbaPixels[px + 1] = hasRough ? channelAt(rough, w, h, x, y, 0) : 200u;
                orm.rgbaPixels[px + 2] = hasMetal ? channelAt(metal, w, h, x, y, 0) : 0u;
                orm.rgbaPixels[px + 3] = 255u;
            }
        }

        // The normal map carries the height field in alpha. Bring it to the
        // albedo's size first so the parallax lookup and the colour agree.
        if (normal.width != w || normal.height != h) {
            std::vector<std::uint8_t> resized(static_cast<std::size_t>(w) * h * 4u);
            for (std::uint32_t y = 0; y < h; ++y)
                for (std::uint32_t x = 0; x < w; ++x)
                    for (std::uint32_t c = 0; c < 3; ++c)
                        resized[(static_cast<std::size_t>(y) * w + x) * 4u + c] = channelAt(normal, w, h, x, y, c);
            normal.rgbaPixels = std::move(resized);
            normal.width = w;
            normal.height = h;
        }
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                normal.rgbaPixels[(static_cast<std::size_t>(y) * w + x) * 4u + 3u] =
                    hasHeight ? channelAt(height, w, h, x, y, 0) : 255u;
            }
        }
        albedo.name = name + "_albedo";
        normal.name = name + "_normal";

        Built built;
        built.sourceSide = albedoD.sourceSide;
        built.tier = std::min(tier, albedoD.sourceSide);
        types::VisualAssetBundle &bundle = built.bundle;
        bundle.name = "PBR material " + name;
        bundle.samplers.push_back(types::SamplerData{});
        bundle.images.push_back(std::move(albedo));
        bundle.images.push_back(std::move(orm));
        bundle.images.push_back(std::move(normal));
        const bool hasEmission = valid(emission);
        if (hasEmission) {
            emission.name = name + "_emission";
            bundle.images.push_back(std::move(emission));
        }
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(bundle.images.size()); ++i)
            bundle.textures.push_back(types::TextureData{.imageIndex = i, .samplerIndex = 0u});

        types::SceneMaterialData data;
        data.name = name;
        data.baseColorFactor = glm::vec4(1.0f);  // the part's Color still tints it
        data.baseColorTextureIndex = 0u;
        data.metallicFactor = 1.0f;
        data.roughnessFactor = 1.0f;
        data.metallicRoughnessTextureIndex = 1u;
        data.occlusionTextureIndex = 1u;
        data.occlusionStrength = 1.0f;
        data.normalMapTextureIndex = 2u;
        data.normalScale = 1.0f;
        if (hasEmission) {
            data.emissiveTextureIndex = 3u;
            data.emissiveFactor = glm::vec3(tuning.emissionStrength);
        }
        data.worldTileSize = tuning.tileMetres;
        data.porosity = tuning.porosity;
        data.parallaxScale = hasHeight ? tuning.heightMetres : 0.0f;
        bundle.materials.push_back(std::move(data));
        return built;
    }

    // ---- first use ----------------------------------------------------------

    std::optional<render::MaterialId> PbrMaterialStore::resolve(const std::string_view name) {
        std::unique_lock lock(mutex_);
        const auto found = entries_.find(std::string(name));
        if (found == entries_.end())
            return std::nullopt;
        Entry &entry = found->second;
        // Another caller is already loading it: wait for that one load.
        loaded_.wait(lock, [&] { return !entry.loading; });
        if (entry.stable)
            return entry.stable;
        if (entry.failed || !gpu_.upload)
            return std::nullopt;

        entry.loading = true;
        const fs::path dir = entry.dir;
        const Tuning tuning = entry.tuning;
        const std::uint32_t tier = std::clamp(kFirstTier, kMinTier, std::max(maxResolution_, kMinTier));
        const auto upload = gpu_.upload;
        lock.unlock();

        std::optional<render::SceneAssetHandles> handles;
        Built built;
        try {
            built = build(dir, found->first, tier, tuning);
            handles = upload(built.bundle);
        } catch (const std::exception &error) {
            std::fprintf(stderr, "[york] PBR material '%s' failed to load: %s\n", found->first.c_str(), error.what());
        }

        lock.lock();
        entry.loading = false;
        std::optional<render::MaterialId> result;
        if (handles && !handles->materials.empty()) {
            entry.stable = handles->materials.front();
            entry.current = *handles;
            entry.tier = built.tier;
            entry.sourceSide = built.sourceSide;
            entry.needTier = built.tier;
            byId_[entry.stable->value] = &*found;
            result = entry.stable;
        } else {
            entry.failed = true;
        }
        loaded_.notify_all();
        return result;
    }

    // ---- streaming ----------------------------------------------------------

    void PbrMaterialStore::observe(const std::span<const render::RenderItem> items, const glm::vec3 &cameraPosition,
                                   const float pxPerMetreAtUnit) {
        std::scoped_lock lock(mutex_);
        if (byId_.empty())
            return;
        pxPerMetreAtUnit_ = pxPerMetreAtUnit;
        for (const render::RenderItem &item : items) {
            if (!item.visible || !item.materialOverride)
                continue;
            const auto found = byId_.find(item.materialOverride->value);
            if (found == byId_.end())
                continue;
            // Distance to the nearest point of the part, not its centre: a
            // floor you stand on is close even when its middle is far away.
            const glm::mat4 &m = item.worldTransform;
            const float extent = 0.5f * std::max({glm::length(glm::vec3(m[0])), glm::length(glm::vec3(m[1])),
                                                  glm::length(glm::vec3(m[2]))});
            const float distance = std::max(0.25f, glm::length(glm::vec3(m[3]) - cameraPosition) - extent);
            found->second->second.nearest = std::min(found->second->second.nearest, distance);
        }
    }

    void PbrMaterialStore::update(const double now) {
        // 1. A finished decode goes to the GPU (outside the lock: it blocks on
        //    the engine's GPU mutex).
        std::optional<Pending> done;
        {
            std::scoped_lock lock(mutex_);
            if (pending_ && pending_->work.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                done = std::move(pending_);
                pending_.reset();
            }
        }
        if (done)
            finish(*done, now);

        // 2. Turn this frame's demand into target tiers.
        std::scoped_lock lock(mutex_);
        lastUpdate_ = now;
        std::vector<EntryMap::value_type *> live;
        std::vector<TierRequest> requests;
        for (auto &node : entries_) {
            Entry &e = node.second;
            if (!e.stable || e.loading)
                continue;
            if (std::isfinite(e.nearest)) {
                e.needTier = tierFor(e.nearest, e.tuning.tileMetres, pxPerMetreAtUnit_, maxResolution_);
                e.needDistance = e.nearest;
                e.lastSeen = now;
            } else if (now - e.lastSeen > kIdleSeconds) {
                e.needTier = kMinTier;
                e.needDistance = std::numeric_limits<float>::infinity();
            }
            e.nearest = std::numeric_limits<float>::infinity();
            live.push_back(&node);
            requests.push_back({.desired = e.needTier, .ceiling = e.sourceSide, .distance = e.needDistance});
        }
        if (live.empty() || pending_)
            return;
        const std::vector<std::uint32_t> target = planTiers(requests, budgetBytes_);

        std::uint64_t resident = 0;
        for (const auto *node : live)
            resident += tierBytes(node->second.tier);
        const bool overBudget = resident > budgetBytes_;

        // 3. Pick one change: sharpen the nearest material that is below its
        //    target; otherwise shrink one that has been above it long enough
        //    (at once when over budget).
        EntryMap::value_type *pick = nullptr;
        std::uint32_t pickTier = 0;
        float pickDistance = std::numeric_limits<float>::infinity();
        std::uint64_t pickSaving = 0;
        bool pickIsUpgrade = false;
        for (std::size_t i = 0; i < live.size(); ++i) {
            Entry &e = live[i]->second;
            const std::uint32_t want = std::min(target[i], e.sourceSide);
            if (want == e.tier || now < e.blockedUntil) {
                e.belowSince = -1.0;
                continue;
            }
            if (want > e.tier) {
                e.belowSince = -1.0;
                if (!pickIsUpgrade || e.needDistance < pickDistance) {
                    pick = live[i];
                    pickTier = want;
                    pickDistance = e.needDistance;
                    pickIsUpgrade = true;
                }
            } else if (!pickIsUpgrade) {
                if (e.belowSince < 0.0)
                    e.belowSince = now;
                if (overBudget || now - e.belowSince >= kDowngradeDelay) {
                    const std::uint64_t saving = tierBytes(e.tier) - tierBytes(want);
                    if (saving > pickSaving) {
                        pick = live[i];
                        pickTier = want;
                        pickSaving = saving;
                    }
                }
            }
        }
        if (pick == nullptr)
            return;
        Entry &e = pick->second;
        Pending next;
        next.name = pick->first;
        next.tier = pickTier;
        next.work = std::async(std::launch::async, [dir = e.dir, name = pick->first, tier = pickTier,
                                                    tuning = e.tuning] {
            return build(dir, name, tier, tuning);
        });
        pending_ = std::move(next);
    }

    void PbrMaterialStore::finish(Pending &done, const double now) {
        Built built;
        try {
            built = done.work.get();
        } catch (const std::exception &error) {
            std::fprintf(stderr, "[york] PBR material '%s' tier %u failed: %s\n", done.name.c_str(), done.tier,
                         error.what());
            std::scoped_lock lock(mutex_);
            if (const auto it = entries_.find(done.name); it != entries_.end())
                it->second.blockedUntil = now + kRetryAfterFailure;
            return;
        }

        render::MaterialId stable;
        render::SceneAssetHandles old;
        GpuHooks gpu;
        {
            std::scoped_lock lock(mutex_);
            const auto it = entries_.find(done.name);
            if (it == entries_.end() || !it->second.stable)
                return;
            stable = *it->second.stable;
            old = it->second.current;
            gpu = gpu_;
        }
        if (!gpu.upload || !gpu.swap || !gpu.retire)
            return;

        render::SceneAssetHandles fresh;
        try {
            fresh = gpu.upload(built.bundle);
        } catch (const std::exception &error) {
            std::fprintf(stderr, "[york] PBR material '%s' upload failed: %s\n", done.name.c_str(), error.what());
            std::scoped_lock lock(mutex_);
            if (const auto it = entries_.find(done.name); it != entries_.end())
                it->second.blockedUntil = now + kRetryAfterFailure;
            return;
        }
        if (fresh.materials.empty())
            return;
        // The new tier landed in a fresh slot; exchange it with the slot parts
        // reference, then the old tier (now in the fresh slot) is retired.
        const render::MaterialId landed = fresh.materials.front();
        gpu.swap(stable, landed);
        render::SceneAssetHandles retired = old;
        retired.materials = {landed};
        gpu.retire(std::move(retired));

        std::scoped_lock lock(mutex_);
        if (const auto it = entries_.find(done.name); it != entries_.end()) {
            Entry &e = it->second;
            e.current = fresh;
            e.current.materials = {stable};  // the bundle's resources now live behind `stable`
            e.tier = built.tier;
            e.sourceSide = built.sourceSide;
            e.belowSince = -1.0;
        }
    }
}
