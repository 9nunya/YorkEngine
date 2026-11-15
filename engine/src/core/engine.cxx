#include "engine/core/engine.hxx"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <utility>

#include <glm/gtx/quaternion.hpp>

#include "engine/render/primitive_meshes.hxx"

namespace york::engine {
    Engine::Engine(EngineConfig config)
        : window_{config.windowWidth, config.windowHeight, std::move(config.windowTitle)},
          visualEngine_{window_},
          visualScene_{world_},
          simulation_{world_},
          inputDevice_{std::make_unique<input::WindowInputDevice>(window_.input(), window_.gamepad())},
          scripting_{world_, simulation_},
          ambientColor_{config.ambientColor} {
        auto camera = std::make_unique<CameraInstance>();
        camera->setLocalPFrame({
            .position = {0.0f, 3.2f, 8.0f},
            .rotation = glm::quatLookAtRH(
                glm::normalize(glm::vec3{0.0f, -0.12f, -1.0f}),
                glm::vec3{0.0f, 1.0f, 0.0f}),
        });
        defaultCamera_ = camera.get();
        defaultCameraDestroyingConnection_ = camera->Destroying.connect([this](Instance *) {
            defaultCamera_ = nullptr;
        });
        world_.addChild(std::move(camera));

        auto observer = std::make_unique<ObserverInstance>();
        observer_ = observer.get();
        observer_->setCurrentCamera(defaultCamera_);
        world_.addChild(std::move(observer));

        addService<InputService>(*inputDevice_);
        addService<WindowService>(window_);
        if (!config.fileSystemRoot.empty())
            addService<FileSystemService>(config.fileSystemRoot);
        // The camera and script services are created after the VM because Engine
        // owns the camera. Publishing them here keeps the Luau globals stable
        // for the whole engine lifetime.
        if (!config.moduleRoot.empty()) scripting_.setModuleRoot(config.moduleRoot);
        if (!config.shaderDirectory.empty()) visualEngine_.setShaderDirectory(config.shaderDirectory);
        scripting_.setInput(*getService<InputService>());
        scripting_.setWindowService(*getService<WindowService>());
        if (auto *fileSystem = getService<FileSystemService>()) scripting_.setFileSystem(*fileSystem);
        scripting_.setCamera(*defaultCamera_);
    }

    Engine::~Engine() {
        defaultCameraDestroyingConnection_.disconnect();
    }

    void Engine::initialize() {
        if (initialized_)
            return;
        visualEngine_.initialize();

        types::VisualAssetBundle primitiveParts;
        primitiveParts.name = "YorkEngine built-in parts";
        auto meshes = detail::makePrimitivePartMeshes();
        for (auto &mesh : meshes)
            primitiveParts.meshes.push_back(std::move(mesh));
        const render::SceneAssetHandles handles = visualEngine_.loadSceneData(primitiveParts);
        visualScene_.setPartMesh(Part::Shape::Box, handles.meshes.at(0));
        visualScene_.setPartMesh(Part::Shape::Cylinder, handles.meshes.at(1));
        visualScene_.setPartMesh(Part::Shape::Ball, handles.meshes.at(2));
        visualScene_.setPartMesh(Part::Shape::Capsule, handles.meshes.at(3));
        initialized_ = true;
    }

    void Engine::run(UpdateFunction update) {
        initialize();
        auto previous = std::chrono::steady_clock::now();
        while (!window_.shouldClose()) {
            platform::Window::pollEvents();
            if (window_.shouldClose())
                break;

            const auto now = std::chrono::steady_clock::now();
            const float deltaSeconds =
                std::chrono::duration<float>(now - previous).count();
            previous = now;

            if (auto *input = getService<InputService>()) input->update(deltaSeconds);
            if (update)
                update(deltaSeconds);
            simulation_.advance(deltaSeconds);
            scripting_.heartbeat(deltaSeconds);
            for (const auto &diagnostic : scripting_.takeDiagnostics())
                std::cerr << "Luau: " << diagnostic << '\n';
            renderWorld();
        }
    }

    render::SceneAssetHandles Engine::loadSceneData(const types::VisualAssetBundle &data) {
        if (!initialized_)
            throw std::logic_error("initialize Engine before loading visual assets");
        return visualEngine_.loadSceneData(data);
    }

    void Engine::renderWorld() {
        CameraInstance *camera = observer_ != nullptr ? observer_->currentCamera() : nullptr;
        if (camera == nullptr || camera->isDestroyed())
            return;

        const auto [width, height] = window_.framebufferSize();
        if (width <= 0 || height <= 0)
            return;
        const render::RenderFrame frame{
            .camera = camera->renderCamera(static_cast<float>(width) / static_cast<float>(height)),
            .ambientColor = ambientColor_,
            .items = visualScene_.renderItems(),
            .lights = visualScene_.lights(),
        };
        visualEngine_.renderFrame(frame);
    }
}
