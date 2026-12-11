#include "engine/platform/platform.hxx"

#include <cstdlib>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <cstdint>
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace york::engine::platform {
    namespace fs = std::filesystem;

    fs::path executablePath() {
        fs::path path;
#if defined(_WIN32)
        // Long paths can exceed MAX_PATH; grow until the name fits.
        std::vector<wchar_t> buffer(MAX_PATH);
        for (;;) {
            const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (length == 0) return {};
            if (length < buffer.size()) {
                path = fs::path{std::wstring{buffer.data(), length}};
                break;
            }
            buffer.resize(buffer.size() * 2);
        }
#elif defined(__APPLE__)
        std::uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);
        std::vector<char> buffer(size + 1, '\0');
        if (_NSGetExecutablePath(buffer.data(), &size) != 0) return {};
        path = fs::path{buffer.data()};
#elif defined(__linux__)
        std::vector<char> buffer(4096);
        for (;;) {
            const ssize_t length = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
            if (length <= 0) return {};
            if (static_cast<std::size_t>(length) < buffer.size()) {
                path = fs::path{std::string{buffer.data(), static_cast<std::size_t>(length)}};
                break;
            }
            buffer.resize(buffer.size() * 2);
        }
#else
        return {};
#endif
        std::error_code error;
        const fs::path canonical = fs::canonical(path, error);
        return error ? path : canonical;
    }

    fs::path homeDirectory() {
#if defined(_WIN32)
        if (const char *profile = std::getenv("USERPROFILE"); profile && *profile) return fs::path{profile};
        const char *drive = std::getenv("HOMEDRIVE");
        const char *folder = std::getenv("HOMEPATH");
        if (drive && folder) return fs::path{std::string{drive} + folder};
#endif
        if (const char *home = std::getenv("HOME"); home && *home) return fs::path{home};
        return {};
    }

    void setEnvironment(const char *name, const std::string &value) {
#if defined(_WIN32)
        _putenv_s(name, value.c_str());
#else
        ::setenv(name, value.c_str(), 1);
#endif
    }
}
