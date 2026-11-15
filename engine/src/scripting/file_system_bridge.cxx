#include "engine/scripting/detail/file_system_bridge.hxx"

#include <exception>
#include <string>
#include <string_view>

#include "engine/filesystem/file_system_service.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        FileSystemService &serviceFrom(lua_State *state) {
            return *static_cast<FileSystemService *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        std::string_view checkPath(lua_State *state, const int index) {
            size_t length = 0;
            const char *path = luaL_checklstring(state, index, &length);
            return std::string_view{path, length};
        }

        void raise(lua_State *state, const std::exception &error) {
            luaL_error(state, "%s", error.what());
        }

        int readFile(lua_State *state) {
            try {
                const std::string contents = serviceFrom(state).readFile(checkPath(state, 2));
                lua_pushlstring(state, contents.data(), contents.size());
                return 1;
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int writeFile(lua_State *state) {
            size_t length = 0;
            const char *contents = luaL_checklstring(state, 3, &length);
            try {
                serviceFrom(state).writeFile(checkPath(state, 2),
                                             std::string_view{contents, length});
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int appendFile(lua_State *state) {
            size_t length = 0;
            const char *contents = luaL_checklstring(state, 3, &length);
            try {
                serviceFrom(state).appendFile(checkPath(state, 2),
                                              std::string_view{contents, length});
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int fileExists(lua_State *state) {
            try {
                lua_pushboolean(state, serviceFrom(state).fileExists(checkPath(state, 2)) ? 1 : 0);
                return 1;
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int directoryExists(lua_State *state) {
            try {
                lua_pushboolean(state, serviceFrom(state).directoryExists(checkPath(state, 2)) ? 1 : 0);
                return 1;
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int createDirectory(lua_State *state) {
            try { serviceFrom(state).createDirectory(checkPath(state, 2)); }
            catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int deleteFile(lua_State *state) {
            try {
                lua_pushboolean(state, serviceFrom(state).deleteFile(checkPath(state, 2)) ? 1 : 0);
                return 1;
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int deleteDirectory(lua_State *state) {
            try {
                lua_pushboolean(state, serviceFrom(state).deleteDirectory(checkPath(state, 2)) ? 1 : 0);
                return 1;
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int listDirectory(lua_State *state) {
            try {
                const auto names = serviceFrom(state).listDirectory(checkPath(state, 2));
                lua_createtable(state, static_cast<int>(names.size()), 0);
                for (std::size_t i = 0; i < names.size(); ++i) {
                    lua_pushlstring(state, names[i].data(), names[i].size());
                    lua_rawseti(state, -2, static_cast<int>(i + 1));
                }
                return 1;
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        int fileSize(lua_State *state) {
            try {
                lua_pushnumber(state, static_cast<double>(serviceFrom(state).fileSize(checkPath(state, 2))));
                return 1;
            } catch (const std::exception &error) { raise(state, error); }
            return 0;
        }

        void setMethod(lua_State *state, FileSystemService *service, const char *name,
                       lua_CFunction function) {
            lua_pushlightuserdata(state, service);
            lua_pushcclosure(state, function, name, 1);
            lua_setfield(state, -2, name);
        }
    }

    void installFileSystem(lua_State *state, FileSystemService &service) {
        lua_getglobal(state, "game");
        if (!lua_istable(state, -1)) {
            lua_pop(state, 1);
            return;
        }
        lua_newtable(state);
        setMethod(state, &service, "ReadFile", readFile);
        setMethod(state, &service, "WriteFile", writeFile);
        setMethod(state, &service, "AppendFile", appendFile);
        setMethod(state, &service, "FileExists", fileExists);
        setMethod(state, &service, "DirectoryExists", directoryExists);
        setMethod(state, &service, "CreateDirectory", createDirectory);
        setMethod(state, &service, "DeleteFile", deleteFile);
        setMethod(state, &service, "DeleteDirectory", deleteDirectory);
        setMethod(state, &service, "ListDirectory", listDirectory);
        setMethod(state, &service, "GetFileSize", fileSize);
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "FileSystem");
        lua_pop(state, 1);
    }
}
