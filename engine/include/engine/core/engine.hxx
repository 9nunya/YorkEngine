#ifndef YORK_ENGINE_ENGINE_HXX
#define YORK_ENGINE_ENGINE_HXX

#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/observer_instance.hxx"
#include "engine/core/service.hxx"
#include "engine/core/world/world.hxx"
#include "engine/filesystem/file_system_service.hxx"
#include "engine/input/input_service.hxx"
#include "engine/input/window_input_device.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/visual_scene.hxx"
#include "engine/scripting/luau_runtime.hxx"
#include "engine/window/window_service.hxx"
#include "platform/window.hxx"
#include "render/visual_engine.hxx"
#include "types/scene_data.hxx"

namespace york::engine {
    struct EngineConfig {
        int windowWidth{1280};
        int windowHeight{720};
        std::string windowTitle{"YorkEngine"};
        glm::vec3 ambientColor{0.08f, 0.08f, 0.08f};
        // When set, project Luau modules can use require() below this directory.
        std::filesystem::path moduleRoot;
        // Packaged hosts provide their own shader directory; empty uses the development default.
        std::filesystem::path shaderDirectory;
        // Optional sandbox root for game.FileSystem. Empty disables script file access.
        std::filesystem::path fileSystemRoot;
    };

    class Engine {
    public:
        using UpdateFunction = std::function<void(float deltaSeconds)>;

        explicit Engine(EngineConfig config = {});
        ~Engine();

        Engine(const Engine &) = delete;
        Engine &operator=(const Engine &) = delete;

        void initialize();
        // Engine owns event polling, timing, and rendering. The optional update
        // callback is the game layer's per-frame entry point.
        void run(UpdateFunction update = {});

        [[nodiscard]] World &world() noexcept { return world_; }
        [[nodiscard]] const World &world() const noexcept { return world_; }
        [[nodiscard]] ObserverInstance &observer() noexcept { return *observer_; }
        [[nodiscard]] const ObserverInstance &observer() const noexcept { return *observer_; }
        [[nodiscard]] CameraInstance *defaultCamera() noexcept { return defaultCamera_; }
        [[nodiscard]] const CameraInstance *defaultCamera() const noexcept { return defaultCamera_; }
        [[nodiscard]] const VisualScene &visualScene() const noexcept { return visualScene_; }
        [[nodiscard]] physics::Simulation &simulation() noexcept { return simulation_; }
        [[nodiscard]] const physics::Simulation &simulation() const noexcept { return simulation_; }
        [[nodiscard]] LuauRuntime &scripting() noexcept { return scripting_; }
        [[nodiscard]] const LuauRuntime &scripting() const noexcept { return scripting_; }

        template <typename T, typename... Args>
        T &addService(Args &&...args) {
            static_assert(std::is_base_of_v<Service, T>,
                          "Engine services must derive from engine::Service");
            if (getService<T>() != nullptr)
                throw std::logic_error("Engine already owns a service of this type");
            auto service = std::make_unique<T>(std::forward<Args>(args)...);
            if (service->parent() != nullptr)
                throw std::logic_error("Services must remain parentless");
            T &result = *service;
            services_.push_back(std::move(service));
            return result;
        }

        template <typename T>
        [[nodiscard]] T *getService() noexcept {
            static_assert(std::is_base_of_v<Service, T>,
                          "Engine services must derive from engine::Service");
            for (const auto &service : services_)
                if (auto *result = dynamic_cast<T *>(service.get()))
                    return result;
            return nullptr;
        }

        template <typename T>
        [[nodiscard]] const T *getService() const noexcept {
            static_assert(std::is_base_of_v<Service, T>,
                          "Engine services must derive from engine::Service");
            for (const auto &service : services_)
                if (auto *result = dynamic_cast<const T *>(service.get()))
                    return result;
            return nullptr;
        }

        [[nodiscard]] render::SceneAssetHandles loadSceneData(const types::VisualAssetBundle &data);
        void setAmbientColor(glm::vec3 color) noexcept { ambientColor_ = color; }
        [[nodiscard]] glm::vec3 ambientColor() const noexcept { return ambientColor_; }

    private:
        void renderWorld();

        platform::Window window_;
        render::VisualEngine visualEngine_;
        World world_;
        VisualScene visualScene_;
        physics::Simulation simulation_;
        std::unique_ptr<input::WindowInputDevice> inputDevice_;
        // Destroy scripting before the World and services it will eventually bind.
        std::vector<std::unique_ptr<Service>> services_;
        LuauRuntime scripting_;
        ObserverInstance *observer_{};
        CameraInstance *defaultCamera_{};
        Event<Instance *>::Connection defaultCameraDestroyingConnection_;
        glm::vec3 ambientColor_;
        bool initialized_{};
    };
}

#endif // YORK_ENGINE_ENGINE_HXX
