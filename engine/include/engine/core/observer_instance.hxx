#ifndef YORK_ENGINE_OBSERVER_INSTANCE_HXX
#define YORK_ENGINE_OBSERVER_INSTANCE_HXX

#include <string>

#include "engine/core/instance.hxx"

namespace york::engine {
    class CameraInstance;

    // An observer selects a camera. It has no position or transform of its own.
    class ObserverInstance final : public Instance {
    public:
        explicit ObserverInstance(std::string name = "Observer");
        ~ObserverInstance() override;

        [[nodiscard]] CameraInstance *currentCamera() const noexcept { return camera_; }
        void setCurrentCamera(CameraInstance *camera);

        Event<CameraInstance *, CameraInstance *> CurrentCameraChanged;

    private:
        CameraInstance *camera_{};
        Event<Instance *>::Connection cameraDestroyingConnection_;
    };
}

#endif // YORK_ENGINE_OBSERVER_INSTANCE_HXX
