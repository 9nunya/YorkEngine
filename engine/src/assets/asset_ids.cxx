#include "engine/assets/asset_ids.hxx"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "engine/project/project.hxx"

namespace york::engine {
    void collectAssetIds(const std::string_view text, AssetIds &out) {
        constexpr std::size_t length = 36;
        const auto hex = [](const char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
        for (std::size_t i = 0; i + length <= text.size(); ++i) {
            if (text[i + 8] != '-')
                continue;
            bool match = true;
            for (std::size_t k = 0; k < length && match; ++k) {
                if (k == 8 || k == 13 || k == 18 || k == 23) match = text[i + k] == '-';
                else match = hex(text[i + k]);
            }
            if (match) {
                out.emplace(text.substr(i, length));
                i += length - 1;
            }
        }
    }

    AssetIds projectAssetIds(const Project &project) {
        AssetIds ids;
        std::error_code ignored;
        for (const char *folder : {"scenes", "src"}) {
            const auto directory = project.resolve(folder, false);
            if (!std::filesystem::is_directory(directory, ignored))
                continue;   // a project need not have scenes
            for (std::filesystem::recursive_directory_iterator it{directory, ignored}, end; it != end; it.increment(ignored)) {
                const std::filesystem::path &path = it->path();
                if (!it->is_regular_file(ignored) ||
                    (path.extension() != ".yorkscene" && path.extension() != ".luau" && path.extension() != ".lua"))
                    continue;
                if (std::ifstream in{path, std::ios::binary}; in)
                    collectAssetIds(std::string{std::istreambuf_iterator<char>{in}, {}}, ids);
            }
        }
        return ids;
    }
}
