#ifndef YORK_ENGINE_SCRIPTING_FILE_SYSTEM_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_FILE_SYSTEM_BRIDGE_HXX

struct lua_State;

namespace york::engine {
    class FileSystemService;

    namespace scripting::detail {
        // Publishes game.FileSystem. The service must outlive the VM.
        void installFileSystem(lua_State *state, FileSystemService &service);
    }
}

#endif // YORK_ENGINE_SCRIPTING_FILE_SYSTEM_BRIDGE_HXX
