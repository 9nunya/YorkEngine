#ifndef YORK_EDITOR_APP_BUNDLE_HXX
#define YORK_EDITOR_APP_BUNDLE_HXX

#include <filesystem>
#include <map>
#include <string>
#include <string_view>

// macOS app bundles made without macOS: `york build` signs them itself, so a
// Mac game can be built on Windows and Linux.
namespace york::editor {
    [[nodiscard]] std::string sha256(std::string_view data);      // 32 raw bytes
    [[nodiscard]] std::string sha256Hex(std::string_view data);

    // The ad-hoc signature `codesign --sign -` would give the app: writes
    // Contents/_CodeSignature/CodeResources into `contents` (files by path
    // under Contents/) and the signature into the executable. The executable
    // must already carry an ad-hoc signature with room to spare in every
    // slice, as release players do (see game/CMakeLists.txt). Throws when not.
    void signAppBundle(std::map<std::string, std::string> &contents, const std::string &executable,
                       const std::string &identifier);

    struct ProductFile {
        std::string data;
        bool executable{};
    };
    // One uncompressed .tar: keeps the executable bit, which a folder on
    // Windows cannot hold.
    void writeTar(const std::filesystem::path &file, const std::map<std::string, ProductFile> &files);
}

#endif // YORK_EDITOR_APP_BUNDLE_HXX
