#ifndef YORK_ENGINE_SCRIPTING_RUN_SERVICE_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_RUN_SERVICE_BRIDGE_HXX

#include <memory>
#include <string>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    namespace physics { class Simulation; }
    class Constraint;

    class RunServiceBridge {
    public:
        using Invoke = scripting::detail::InvokeCallback;
        RunServiceBridge(lua_State *state, physics::Simulation *simulation, Invoke invoke);
        ~RunServiceBridge();
        RunServiceBridge(const RunServiceBridge &) = delete;
        RunServiceBridge &operator=(const RunServiceBridge &) = delete;
        void install();
        void heartbeat(float deltaSeconds);
        // Runs after the AnimationSystem has posed every Animator and before
        // rendering, so scripts can apply IK or other final-pose corrections.
        void preRender(float deltaSeconds);
        void pushBroken(lua_State *thread, Constraint &constraint);
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_RUN_SERVICE_BRIDGE_HXX
