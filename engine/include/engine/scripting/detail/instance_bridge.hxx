#ifndef YORK_ENGINE_SCRIPTING_INSTANCE_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_INSTANCE_BRIDGE_HXX

#include <memory>

struct lua_State;

namespace york::engine {
    class World;
    class CameraInstance;
    class RunServiceBridge;
    namespace physics { class Simulation; }

    // The VM must be closed before the bridge and World are destroyed.
    class InstanceBridge {
    public:
        explicit InstanceBridge(World &world, physics::Simulation *simulation = nullptr,
                                RunServiceBridge *signals = nullptr);
        ~InstanceBridge();
        InstanceBridge(const InstanceBridge &) = delete;
        InstanceBridge &operator=(const InstanceBridge &) = delete;
        void install(lua_State *state);
        // Exposes the Engine-owned camera as game.Camera. Calling this after
        // construction lets the Engine create the camera after the VM exists.
        void setCamera(lua_State *state, CameraInstance *camera);
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_INSTANCE_BRIDGE_HXX
