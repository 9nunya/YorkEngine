#ifndef YORK_ENGINE_SCRIPTING_AUDIO_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_AUDIO_BRIDGE_HXX

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    class AudioService;
    class Instance;
    class SoundInstance;

    // Scripting side of the audio system: game.AudioService (also game.Audio)
    // and the Ended signal of Sound instances.
    class AudioServiceBridge {
    public:
        using Invoke = scripting::detail::InvokeCallback;
        AudioServiceBridge(lua_State *state, Invoke invoke);
        ~AudioServiceBridge();
        AudioServiceBridge(const AudioServiceBridge &) = delete;
        AudioServiceBridge &operator=(const AudioServiceBridge &) = delete;
        // Publishes the service; it must outlive the VM. Without it Sounds
        // still exist as instances but never play.
        void install(AudioService &service);
        void pushEnded(lua_State *thread, SoundInstance &sound);
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };

    namespace scripting::detail {
        // Pushes a member of a Sound (property, method or the Ended signal).
        // Returns false without changing the stack when `instance` is not a
        // Sound or the key is not one of its members.
        bool pushSoundMember(lua_State *state, AudioServiceBridge *bridge, Instance &instance,
                             std::string_view key);
        // Assigns the value at `valueIndex` to a Sound property. Returns false
        // when `instance` is not a Sound or the key is not a writable member.
        bool setSoundMember(lua_State *state, Instance &instance, std::string_view key, int valueIndex);
    }
}

#endif // YORK_ENGINE_SCRIPTING_AUDIO_BRIDGE_HXX
