#include "engine/core/observer_instance.hxx"

#include <stdexcept>
#include <utility>

#include "engine/render/camera_instance.hxx"

namespace york::engine {
    ObserverInstance::ObserverInstance(std::string name)
        : Instance{{}, InstanceType::Observer, std::move(name)} {}

    ObserverInstance::~ObserverInstance() {
        cameraDestroyingConnection_.disconnect();
    }

    void ObserverInstance::setCurrentCamera(CameraInstance *camera) {
        if (camera == camera_)
            return;
        if (camera != nullptr && camera->isDestroyed())
            throw std::invalid_argument("an Observer cannot select a destroyed Camera");

        CameraInstance *oldCamera = camera_;
        cameraDestroyingConnection_.disconnect();
        camera_ = camera;
        if (camera_ != nullptr) {
            cameraDestroyingConnection_ = camera_->Destroying.connect([this](Instance *) {
                setCurrentCamera(nullptr);
            });
        }
        CurrentCameraChanged.fire(camera_, oldCamera);
    }
}
