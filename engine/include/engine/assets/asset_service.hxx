#ifndef YORK_ENGINE_ASSETS_ASSET_SERVICE_HXX
#define YORK_ENGINE_ASSETS_ASSET_SERVICE_HXX

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "engine/assets/asset_manager.hxx"
#include "engine/core/event.hxx"
#include "engine/core/service.hxx"

namespace york::engine {
    // One Load call: a set of assets and how far along they are. Lives on the script thread.
    struct AssetLoad {
        std::uint64_t number{};
        std::vector<std::string> ids;
        // IDs that could not even be queued (unknown, or not a loadable kind): counted as failed.
        std::set<std::string, std::less<>> rejected;
        bool done{false};
        bool cancelled{false};
    };

    struct AssetLoadProgress {
        std::size_t total{};
        std::size_t loaded{};
        std::size_t failed{};
        double fraction{1.0};
        [[nodiscard]] bool done() const noexcept { return loaded + failed >= total; }
    };

    // The scripts' view of the asset system (game.Assets): load sets of assets and watch them,
    // named groups for level transitions, memory totals and budgets. The Engine wires the hooks.
    class AssetService final : public Service {
    public:
        struct Hooks {
            std::function<bool(std::string_view)> request;      // queue an asset
            std::function<bool(std::string_view)> unload;       // free a loaded asset
            std::function<std::uint64_t()> residentBytes;       // the process's physical memory
        };

        AssetService(AssetManager &manager, Hooks hooks) : Service{"AssetService"}, manager_{manager}, hooks_{std::move(hooks)} {}

        [[nodiscard]] AssetManager &manager() noexcept { return manager_; }

        std::shared_ptr<AssetLoad> load(std::vector<std::string> ids) {
            auto handle = std::make_shared<AssetLoad>();
            handle->number = ++lastNumber_;
            for (const std::string &id : ids)
                if (!hooks_.request(id) && manager_.state(id) == AssetState::Unloaded)
                    handle->rejected.insert(id);
            handle->ids = std::move(ids);
            active_.push_back(handle);
            return handle;
        }

        [[nodiscard]] AssetLoadProgress progress(const AssetLoad &handle) const {
            const AssetManager::Progress base = manager_.progress(handle.ids);
            AssetLoadProgress result;
            result.total = handle.ids.size();
            std::size_t rejected = 0;
            for (const std::string &id : handle.rejected)
                if (manager_.state(id) == AssetState::Unloaded)
                    ++rejected;
            result.loaded = base.ready;
            result.failed = base.failed + rejected;
            // A rejected ID never reaches the manager, which counts it as not started.
            const double share = result.total > 0 ? static_cast<double>(rejected) / static_cast<double>(result.total) : 0.0;
            result.fraction = result.total == 0 ? 1.0 : std::min(1.0, base.fraction * (1.0 - share) + share);
            if (handle.cancelled) result.fraction = std::max(result.fraction, 0.0);
            return result;
        }

        void createGroup(std::string name, std::vector<std::string> ids) { groups_[std::move(name)] = std::move(ids); }
        [[nodiscard]] const std::vector<std::string> *group(std::string_view name) const {
            const auto found = groups_.find(name);
            return found == groups_.end() ? nullptr : &found->second;
        }
        [[nodiscard]] std::vector<std::string> groupNames() const {
            std::vector<std::string> names;
            for (const auto &[name, ids] : groups_) names.push_back(name);
            return names;
        }

        bool unload(std::string_view id) { return hooks_.unload(id); }
        [[nodiscard]] std::uint64_t residentBytes() const { return hooks_.residentBytes ? hooks_.residentBytes() : 0; }

        // 0 = no budget.
        void setBudget(const bool gpu, const std::uint64_t bytes) { (gpu ? gpuBudget_ : cpuBudget_) = bytes; }
        [[nodiscard]] std::uint64_t budget(const bool gpu) const { return gpu ? gpuBudget_ : cpuBudget_; }

        // On the script thread, each frame: announces finished loads, and warns once when the
        // loaded assets pass a budget.
        void pump() {
            for (auto it = active_.begin(); it != active_.end();) {
                const auto handle = *it;
                if (!handle->done && progress(*handle).done()) {
                    handle->done = true;
                    Completed.fire(handle);
                }
                it = handle->done ? active_.erase(it) : it + 1;
            }
            const AssetManager::Totals totals = manager_.totals();
            const auto check = [&](const bool gpu, const std::uint64_t used, bool &over) {
                const std::uint64_t limit = budget(gpu);
                const bool now = limit != 0 && used > limit;
                if (now && !over)
                    Warning.fire(std::string{gpu ? "GPU" : "CPU"} + " asset memory " + std::to_string(used >> 20) +
                                 " MB is over the " + std::to_string(limit >> 20) + " MB budget");
                over = now;
            };
            check(true, totals.memory.gpuBytes, gpuOver_);
            check(false, totals.memory.cpuBytes, cpuOver_);
        }

        Event<const std::shared_ptr<AssetLoad> &> Completed;
        Event<const AssetEvent &> Settled;
        Event<const std::string &> Warning;

    private:
        AssetManager &manager_;
        Hooks hooks_;
        std::uint64_t lastNumber_{};
        std::vector<std::shared_ptr<AssetLoad>> active_;
        std::map<std::string, std::vector<std::string>, std::less<>> groups_;
        std::uint64_t cpuBudget_{};
        std::uint64_t gpuBudget_{};
        bool cpuOver_{false};
        bool gpuOver_{false};
    };
}

#endif // YORK_ENGINE_ASSETS_ASSET_SERVICE_HXX
