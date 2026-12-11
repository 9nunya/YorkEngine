#ifndef YORK_ENGINE_PLATFORM_PLATFORM_HXX
#define YORK_ENGINE_PLATFORM_PLATFORM_HXX

#include <filesystem>
#include <string>

// The few operating-system queries the engine and its tools need, answered
// the same way on macOS, Windows and Linux.
namespace york::engine::platform {
    // Absolute path of the running executable, symlinks resolved; empty if
    // the system cannot tell. Asks the OS, so it does not depend on argv[0],
    // the working directory or PATH.
    [[nodiscard]] std::filesystem::path executablePath();

    // The user's home folder (HOME, or USERPROFILE on Windows); empty if unset.
    [[nodiscard]] std::filesystem::path homeDirectory();

    // Sets a variable in this process's environment (inherited by children).
    void setEnvironment(const char *name, const std::string &value);
}

#endif // YORK_ENGINE_PLATFORM_PLATFORM_HXX
