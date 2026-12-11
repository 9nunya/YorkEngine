#ifndef YORK_ENGINE_SCRIPTING_INSTANCE_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_INSTANCE_BRIDGE_HXX

#include <functional>
#include <string>
#include <memory>

#include "engine/reflection/reflection.hxx"

struct lua_State;

namespace york::engine {
    class World;
    class Instance;
    class AnimationBridge;
    class AudioServiceBridge;
    class CameraInstance;
    class RunServiceBridge;
    class UiBridge;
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
        // Script value <-> Instance, for bridges that carry Instances (the network layer).
        void pushInstance(lua_State *state, Instance *instance);
        [[nodiscard]] static Instance *instanceAt(lua_State *state, int index);
        // Asked before a script writes an Instance property; a non-empty answer is the error raised instead.
        // Told about every Instance a script creates (before it is parented anywhere).
        void setCreateHook(std::function<void(lua_State *, Instance &)> hook);
        void setWriteGuard(std::function<std::string(lua_State *, Instance &)> guard);
        // Exposes the Engine-owned camera as game.Camera. Calling this after
        // construction lets the Engine create the camera after the VM exists.
        void setCamera(lua_State *state, CameraInstance *camera);
        // Where Sound instances get their Ended signal; null leaves it unavailable.
        void setAudio(AudioServiceBridge *audio);
        // Where UI Instances get their members and event signals; null leaves
        // them without any.
        void setUi(UiBridge *ui);
        // Where Animators and skinned MeshParts get their members; null
        // leaves them without any.
        void setAnimation(AnimationBridge *animation);
        // Asset resolvers for registry properties set from scripts (a
        // MeshPart's MeshAsset); its simulation is ignored.
        void setPropertyContext(reflection::PropertyContext context);
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_INSTANCE_BRIDGE_HXX
