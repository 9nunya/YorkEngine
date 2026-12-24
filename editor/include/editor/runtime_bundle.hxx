#ifndef YORK_EDITOR_RUNTIME_BUNDLE_HXX
#define YORK_EDITOR_RUNTIME_BUNDLE_HXX

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>

namespace york::editor {
    // The files `york` and `york-editor` carry inside themselves, so either
    // binary works wherever it is installed: the Release york-player that
    // `york build` wraps games around, the engine's GLSL shaders, the editor
    // fonts and YorkEngine.d.luau. The build embeds them as one pack (see
    // editor/embed); the executable hands it over at startup.
    void setEmbeddedRuntimeBundle(std::span<const std::byte> bundle) noexcept;
    [[nodiscard]] bool hasEmbeddedRuntimeBundle() noexcept;

    // The bundle unpacked into a per-user cache folder named after its
    // content hash: ~/Library/Caches/York on macOS, $XDG_CACHE_HOME/york (or
    // ~/.cache/york) on Linux, %LOCALAPPDATA%\York\Cache on Windows. Written
    // once, atomically; later calls (and later runs) reuse it. nullopt when
    // this binary carries no bundle or it cannot be unpacked (the reason is
    // in `error` when given).
    [[nodiscard]] std::optional<std::filesystem::path> runtimeBundleDirectory(std::string *error = nullptr);

    // The player for another platform ("windows-x64", "linux-arm64", "macos"),
    // for `york build --target`: the one of this york's own release, downloaded
    // from GitHub on first use, checked against the release's SHA256SUMS and
    // kept in the cache folder above. The folder holds york-player[.exe] and,
    // for macOS, vulkan/libMoltenVK.dylib. YORK_PLAYERS names a folder or URL
    // to take the york-player-*.ypak files and SHA256SUMS from instead.
    // Throws std::runtime_error with the reason when there is none.
    [[nodiscard]] std::filesystem::path playerDirectory(const std::string &platform);

    // macOS release builds carry MoltenVK as well: use it for this process, so
    // york and york-editor draw on a Mac without Homebrew or the Vulkan SDK.
    // YORK_VULKAN_LOADER, when set, wins. Does nothing when none is carried.
    void useBundledVulkan();
}

#endif // YORK_EDITOR_RUNTIME_BUNDLE_HXX
