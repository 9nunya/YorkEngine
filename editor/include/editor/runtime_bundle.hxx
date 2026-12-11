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
}

#endif // YORK_EDITOR_RUNTIME_BUNDLE_HXX
