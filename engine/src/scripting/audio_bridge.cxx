#include "engine/scripting/detail/audio_bridge.hxx"
#include "engine/scripting/detail/constraint_bridge.hxx"

#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "engine/audio/audio_service.hxx"
#include "engine/audio/sound_instance.hxx"
#include "engine/core/positional_instance.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    namespace {
        using scripting::detail::checkInstance;
        using scripting::detail::dispatchSignal;
        using scripting::detail::invalidateSignal;
        using scripting::detail::pushSignal;
        using scripting::detail::Signal;

        AudioService &serviceFrom(lua_State *state) {
            return *static_cast<AudioService *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        // Methods are called as `audio:Method(...)`; the unbound form is
        // accepted so helper callbacks keep working.
        int argumentOffset(lua_State *state) {
            return lua_istable(state, 1) ? 1 : 0;
        }

        float checkFloat(lua_State *state, const int index) {
            const double value = luaL_checknumber(state, index);
            if (!std::isfinite(value))
                luaL_error(state, "number must be finite");
            return static_cast<float>(value);
        }

        glm::vec3 checkPosition(lua_State *state, const int index) {
            const LUA_VECTOR_TYPE *value = luaL_checkvector(state, index);
            const glm::vec3 result{value[0], value[1], value[2]};
            if (!std::isfinite(result.x) || !std::isfinite(result.y) || !std::isfinite(result.z))
                luaL_error(state, "Position must be finite");
            return result;
        }

        // PlayOneShot(asset, options?) -> boolean
        int playOneShot(lua_State *state) {
            AudioService &service = serviceFrom(state);
            const int offset = argumentOffset(state);
            const std::string_view asset{luaL_checkstring(state, offset + 1)};
            OneShotOptions options;
            std::string group;
            if (!lua_isnoneornil(state, offset + 2)) {
                luaL_checktype(state, offset + 2, LUA_TTABLE);
                const int table = lua_absindex(state, offset + 2);
                lua_pushnil(state);
                while (lua_next(state, table) != 0) {
                    if (lua_type(state, -2) != LUA_TSTRING)
                        luaL_error(state, "PlayOneShot options must have string keys");
                    const std::string_view key{lua_tostring(state, -2)};
                    if (key == "Position") options.position = checkPosition(state, -1);
                    else if (key == "Volume") options.volume = checkFloat(state, -1);
                    else if (key == "Pitch") options.pitch = checkFloat(state, -1);
                    else if (key == "RollOffMinDistance") options.rollOffMinDistance = checkFloat(state, -1);
                    else if (key == "RollOffMaxDistance") options.rollOffMaxDistance = checkFloat(state, -1);
                    else if (key == "Group") group = luaL_checkstring(state, -1);
                    else if (key == "AffectedByTimeScale") options.affectedByTimeScale = luaL_checkboolean(state, -1);
                    else luaL_error(state, "unknown PlayOneShot option '%s'", key.data());
                    lua_pop(state, 1);
                }
            }
            options.group = group;
            try {
                lua_pushboolean(state, service.playOneShot(asset, options) ? 1 : 0);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 1;
        }

        int preload(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).preload(luaL_checkstring(state, argumentOffset(state) + 1)) ? 1 : 0);
            return 1;
        }

        int setMasterVolume(lua_State *state) {
            try { serviceFrom(state).setMasterVolume(checkFloat(state, argumentOffset(state) + 1)); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        int getMasterVolume(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).masterVolume());
            return 1;
        }

        int setGroupVolume(lua_State *state) {
            const int offset = argumentOffset(state);
            const std::string_view group{luaL_checkstring(state, offset + 1)};
            try { serviceFrom(state).setGroupVolume(group, checkFloat(state, offset + 2)); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        int getGroupVolume(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).groupVolume(luaL_checkstring(state, argumentOffset(state) + 1)));
            return 1;
        }

        int setListener(lua_State *state) {
            const int index = argumentOffset(state) + 1;
            if (lua_isnoneornil(state, index)) {
                serviceFrom(state).setListener(nullptr);
                return 0;
            }
            const auto *listener = dynamic_cast<const PositionalInstance *>(&checkInstance(state, index));
            if (listener == nullptr)
                luaL_error(state, "the listener must be a positional Instance (a Part or a Camera) or nil");
            serviceFrom(state).setListener(listener);
            return 0;
        }

        int stopAll(lua_State *state) {
            serviceFrom(state).stopAll();
            return 0;
        }

        int setMaxVoices(lua_State *state) {
            const double count = luaL_checknumber(state, argumentOffset(state) + 1);
            if (!std::isfinite(count) || count < 1.0 || count > 128.0)
                luaL_error(state, "voice limit must be between 1 and 128");
            serviceFrom(state).setMaxVoices(static_cast<std::size_t>(count));
            return 0;
        }

        int getMaxVoices(lua_State *state) {
            lua_pushnumber(state, static_cast<double>(serviceFrom(state).maxVoices()));
            return 1;
        }

        int getActiveVoices(lua_State *state) {
            lua_pushnumber(state, static_cast<double>(serviceFrom(state).activeVoices()));
            return 1;
        }

        int isDeviceAvailable(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).deviceAvailable() ? 1 : 0);
            return 1;
        }

        void setMethod(lua_State *state, AudioService *service, const char *name, lua_CFunction function) {
            lua_pushlightuserdata(state, service);
            lua_pushcclosure(state, function, name, 1);
            lua_setfield(state, -2, name);
        }

        // ---- Sound methods ----------------------------------------------------

        SoundInstance &requireSound(lua_State *state) {
            auto *sound = dynamic_cast<SoundInstance *>(&checkInstance(state, 1));
            if (sound == nullptr)
                luaL_error(state, "method does not apply to this Instance");
            return *sound;
        }

        int soundPlay(lua_State *state) { requireSound(state).play(); return 0; }
        int soundPause(lua_State *state) { requireSound(state).pause(); return 0; }
        int soundStop(lua_State *state) { requireSound(state).stop(); return 0; }
    }

    class AudioServiceBridge::Impl {
    public:
        Impl(lua_State *state, Invoke invoke) : state{state}, invoke{std::move(invoke)} {}

        struct EndedSignal {
            SoundInstance *owner{};
            std::shared_ptr<Signal> signal;
            Event<>::Connection ended;
            Event<Instance *>::Connection destroying;
        };

        ~Impl() {
            for (auto &entry : endedSignals) {
                entry.ended.disconnect();
                entry.destroying.disconnect();
                invalidateSignal(*entry.signal);
            }
        }

        void pushEnded(lua_State *thread, SoundInstance &sound) {
            // Dead owners are removed on the next lookup, so reusing a native
            // address cannot resurrect a signal for a different Instance.
            std::erase_if(endedSignals, [](const EndedSignal &entry) { return !entry.signal->alive; });
            for (const auto &entry : endedSignals) {
                if (entry.owner == &sound) {
                    pushSignal(thread, entry.signal);
                    return;
                }
            }
            auto signal = std::make_shared<Signal>(state);
            EndedSignal entry;
            entry.owner = &sound;
            entry.signal = signal;
            entry.ended = sound.Ended.connect([this, signal] {
                dispatchSignal(*signal, invoke, {}, diagnostics);
            });
            entry.destroying = sound.Destroying.connect([signal](Instance *) { invalidateSignal(*signal); });
            endedSignals.push_back(std::move(entry));
            pushSignal(thread, signal);
        }

        void install(AudioService &service) {
            scripting::detail::installSignalMetatables(state);
            lua_getglobal(state, "game");
            if (!lua_istable(state, -1)) {
                lua_pop(state, 1);
                return;
            }
            lua_newtable(state);
            setMethod(state, &service, "PlayOneShot", playOneShot);
            setMethod(state, &service, "Preload", preload);
            setMethod(state, &service, "SetMasterVolume", setMasterVolume);
            setMethod(state, &service, "GetMasterVolume", getMasterVolume);
            setMethod(state, &service, "SetGroupVolume", setGroupVolume);
            setMethod(state, &service, "GetGroupVolume", getGroupVolume);
            setMethod(state, &service, "SetListener", setListener);
            setMethod(state, &service, "StopAll", stopAll);
            setMethod(state, &service, "SetMaxVoices", setMaxVoices);
            setMethod(state, &service, "GetMaxVoices", getMaxVoices);
            setMethod(state, &service, "GetActiveVoices", getActiveVoices);
            setMethod(state, &service, "IsDeviceAvailable", isDeviceAvailable);
            lua_setreadonly(state, -1, true);
            // game:GetService("AudioService") finds the first name; game.Audio is the short one.
            lua_pushvalue(state, -1);
            lua_setfield(state, -3, "AudioService");
            lua_setfield(state, -2, "Audio");
            lua_pop(state, 1);
        }

        lua_State *state;
        Invoke invoke;
        std::vector<EndedSignal> endedSignals;
        std::vector<std::string> diagnostics;
    };

    AudioServiceBridge::AudioServiceBridge(lua_State *state, Invoke invoke)
        : impl_{std::make_unique<Impl>(state, std::move(invoke))} {}
    AudioServiceBridge::~AudioServiceBridge() = default;
    void AudioServiceBridge::install(AudioService &service) { impl_->install(service); }
    void AudioServiceBridge::pushEnded(lua_State *thread, SoundInstance &sound) { impl_->pushEnded(thread, sound); }
    std::vector<std::string> AudioServiceBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }

    namespace scripting::detail {
        bool pushSoundMember(lua_State *state, AudioServiceBridge *bridge, Instance &instance,
                             const std::string_view key) {
            auto *sound = dynamic_cast<SoundInstance *>(&instance);
            if (sound == nullptr)
                return false;
            if (key == "SoundAsset") lua_pushlstring(state, sound->soundAsset().data(), sound->soundAsset().size());
            else if (key == "Volume") lua_pushnumber(state, sound->volume());
            else if (key == "Pitch") lua_pushnumber(state, sound->pitch());
            else if (key == "Looped") lua_pushboolean(state, sound->looped() ? 1 : 0);
            else if (key == "Group") lua_pushlstring(state, sound->group().data(), sound->group().size());
            else if (key == "RollOffMinDistance") lua_pushnumber(state, sound->rollOffMinDistance());
            else if (key == "RollOffMaxDistance") lua_pushnumber(state, sound->rollOffMaxDistance());
            else if (key == "AffectedByTimeScale") lua_pushboolean(state, sound->affectedByTimeScale() ? 1 : 0);
            else if (key == "Autoplay") lua_pushboolean(state, sound->autoplay() ? 1 : 0);
            else if (key == "TimePosition") lua_pushnumber(state, sound->timePosition());
            else if (key == "TimeLength") lua_pushnumber(state, sound->timeLength());
            else if (key == "Playing") lua_pushboolean(state, sound->playing() ? 1 : 0);
            else if (key == "Paused") lua_pushboolean(state, sound->paused() ? 1 : 0);
            else if (key == "Play" || key == "Resume") lua_pushcfunction(state, soundPlay, "Play");
            else if (key == "Pause") lua_pushcfunction(state, soundPause, "Pause");
            else if (key == "Stop") lua_pushcfunction(state, soundStop, "Stop");
            else if (key == "Ended") {
                if (bridge == nullptr)
                    luaL_error(state, "Sound.Ended is unavailable in this runtime");
                bridge->pushEnded(state, *sound);
            } else return false;
            return true;
        }

        bool setSoundMember(lua_State *state, Instance &instance, const std::string_view key, const int valueIndex) {
            auto *sound = dynamic_cast<SoundInstance *>(&instance);
            if (sound == nullptr)
                return false;
            try {
                if (key == "SoundAsset") sound->setSoundAsset(luaL_checkstring(state, valueIndex));
                else if (key == "Volume") sound->setVolume(checkFloat(state, valueIndex));
                else if (key == "Pitch") sound->setPitch(checkFloat(state, valueIndex));
                else if (key == "Looped") sound->setLooped(luaL_checkboolean(state, valueIndex));
                else if (key == "Group") sound->setGroup(luaL_checkstring(state, valueIndex));
                else if (key == "RollOffMinDistance") sound->setRollOffMinDistance(checkFloat(state, valueIndex));
                else if (key == "RollOffMaxDistance") sound->setRollOffMaxDistance(checkFloat(state, valueIndex));
                else if (key == "AffectedByTimeScale") sound->setAffectedByTimeScale(luaL_checkboolean(state, valueIndex));
                else if (key == "Autoplay") sound->setAutoplay(luaL_checkboolean(state, valueIndex));
                else if (key == "TimePosition") sound->setTimePosition(checkFloat(state, valueIndex));
                else return false;
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return true;
        }
    }
}
