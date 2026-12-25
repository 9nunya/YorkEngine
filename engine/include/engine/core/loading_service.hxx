#ifndef YORK_ENGINE_LOADING_SERVICE_HXX
#define YORK_ENGINE_LOADING_SERVICE_HXX

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/assets/asset_manager.hxx"
#include "engine/core/event.hxx"
#include "engine/core/service.hxx"

namespace york::engine {
    // What the engine is doing between launch and a playable game, readable from
    // any thread and reached from Luau as game.Loading. The boot thread, the
    // sim worker and (later) the asset loaders all report here; scripts only
    // ever hear about it on their own thread, through pump().
    class LoadingService final : public Service {
    public:
        enum class Phase : std::uint8_t {
            Starting,    // the window and the engine's objects
            Renderer,    // device, shaders and pipelines
            Materials,   // built-in meshes and materials
            Project,     // the startup scene and the entry script
            Ready,       // the engine has nothing left to load on its own
        };

        LoadingService() : Service{"LoadingService"} {}

        [[nodiscard]] static std::string_view name(const Phase phase) noexcept {
            switch (phase) {
            case Phase::Starting: return "Starting";
            case Phase::Renderer: return "Renderer";
            case Phase::Materials: return "Materials";
            case Phase::Project: return "Project";
            case Phase::Ready: return "Ready";
            }
            return "Starting";
        }

        // Moves to `phase` (never backwards) and records what is happening.
        // Safe from any thread.
        void enter(const Phase phase, std::string stage = {}) {
            const std::scoped_lock lock{mutex_};
            if (!stage.empty())
                stage_ = std::move(stage);
            if (started_ && phase <= phase_.load(std::memory_order_relaxed))
                return;
            started_ = true;
            phase_.store(phase, std::memory_order_release);
            queue_.push_back(phase);
        }

        // What is happening, without a change of phase. Safe from any thread.
        void setStage(std::string stage) {
            const std::scoped_lock lock{mutex_};
            stage_ = std::move(stage);
        }

        // Where the assets are; set once, before any script runs.
        void setAssets(std::function<AssetLoading()> source) { assets_ = std::move(source); }
        [[nodiscard]] AssetLoading assets() const { return assets_ ? assets_() : AssetLoading{}; }

        [[nodiscard]] Phase phase() const noexcept { return phase_.load(std::memory_order_acquire); }
        [[nodiscard]] bool ready() const noexcept { return phase() == Phase::Ready; }
        [[nodiscard]] std::string stage() const {
            const std::scoped_lock lock{mutex_};
            return stage_;
        }
        // 0..1 across the phases. The assets have a figure of their own: assets().
        [[nodiscard]] float progress() const noexcept {
            switch (phase()) {
            case Phase::Starting: return 0.02f;
            case Phase::Renderer: return 0.10f;
            case Phase::Materials: return 0.70f;
            case Phase::Project: return 0.85f;
            case Phase::Ready: return 1.0f;
            }
            return 0.0f;
        }

        // On the thread that runs scripts: announces the phases entered since the
        // last call, in order. Listeners therefore never run on the boot thread.
        void pump() {
            std::vector<Phase> entered;
            {
                const std::scoped_lock lock{mutex_};
                entered.swap(queue_);
            }
            std::vector<std::string> scenes;
            {
                const std::scoped_lock lock{mutex_};
                scenes.swap(scenesDone_);
            }
            for (const std::string &name : scenes)
                SceneLoaded.fire(name);
            for (const Phase phase : entered) {
                PhaseChanged.fire(phase);
                if (phase == Phase::Ready)
                    Ready.fire();
            }
        }

        // A scene change in flight (SceneService:LoadScene waits for the scene's assets first).
        // Safe from any thread; SceneLoaded is announced from pump() like the phases.
        void beginScene(std::string name) {
            const std::scoped_lock lock{mutex_};
            sceneName_ = std::move(name);
            sceneDone_ = 0;
            sceneTotal_ = 0;
            sceneLoading_.store(true, std::memory_order_release);
        }
        void sceneAssets(const std::size_t done, const std::size_t total) {
            sceneDone_ = done;
            sceneTotal_ = total;
        }
        void endScene(const bool loaded) {
            const std::scoped_lock lock{mutex_};
            sceneLoading_.store(false, std::memory_order_release);
            if (loaded)
                scenesDone_.push_back(sceneName_);
        }
        [[nodiscard]] bool sceneLoading() const noexcept { return sceneLoading_.load(std::memory_order_acquire); }
        // 0..1 over the assets the pending scene needs (1 when it needs none).
        [[nodiscard]] float sceneProgress() const noexcept {
            const std::size_t total = sceneTotal_.load();
            return total == 0 ? 1.0f : static_cast<float>(sceneDone_.load()) / static_cast<float>(total);
        }
        [[nodiscard]] std::string sceneName() const {
            const std::scoped_lock lock{mutex_};
            return sceneName_;
        }

        Event<Phase> PhaseChanged;
        Event<> Ready;
        Event<const std::string &> SceneLoaded;

    private:
        mutable std::mutex mutex_;
        std::atomic<Phase> phase_{Phase::Starting};
        std::string stage_{"Starting"};
        std::vector<Phase> queue_;
        std::vector<std::string> scenesDone_;
        std::string sceneName_;
        std::atomic<bool> sceneLoading_{false};
        std::atomic<std::size_t> sceneDone_{0}, sceneTotal_{0};
        bool started_{false};
        std::function<AssetLoading()> assets_;
    };
}

#endif // YORK_ENGINE_LOADING_SERVICE_HXX
