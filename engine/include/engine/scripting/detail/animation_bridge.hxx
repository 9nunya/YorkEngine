#ifndef YORK_ENGINE_SCRIPTING_ANIMATION_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_ANIMATION_BRIDGE_HXX

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    class AnimationClip;
    class Instance;
    class MotionDatabase;

    // Scripting side of animation: Animator and skinned-MeshPart members,
    // and the AnimationTrack handle with its Stopped, DidLoop and Ended
    // signals.
    class AnimationBridge {
    public:
        using Invoke = scripting::detail::InvokeCallback;
        // "<asset id>" (the file's first clip) or "<asset id>#<clip name or
        // index>" to a loaded clip; null for an unknown asset or clip.
        using ClipResolver = std::function<std::shared_ptr<const AnimationClip>(std::string_view key)>;
        // A .yorkmotion asset id to its parsed database; null when unknown.
        using MotionResolver = std::function<std::shared_ptr<const MotionDatabase>(std::string_view assetId)>;

        AnimationBridge(lua_State *state, Invoke invoke);
        ~AnimationBridge();
        AnimationBridge(const AnimationBridge &) = delete;
        AnimationBridge &operator=(const AnimationBridge &) = delete;

        void install();
        // Without a resolver LoadAnimation reports that assets are unavailable.
        void setClipResolver(ClipResolver resolver);
        // Without one MotionMatcher:LoadDatabase reports assets unavailable.
        void setMotionResolver(MotionResolver resolver);
        [[nodiscard]] std::vector<std::string> takeDiagnostics();

        // Pushes a member of an Animator or of a MeshPart (joint access).
        // Returns false without changing the stack for any other key.
        bool pushMember(lua_State *state, Instance &instance, std::string_view key);
        // Assigns a writable Animator member. False for any other key.
        bool setMember(lua_State *state, Instance &instance, std::string_view key, int valueIndex);

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_ANIMATION_BRIDGE_HXX
