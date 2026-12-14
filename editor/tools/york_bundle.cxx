// york-bundle: packs the files a self-contained `york` / `york-editor` carries
// inside itself (the Release york-player, engine shaders, editor fonts, the
// Luau definitions) into one GamePack. The build embeds the result in the
// binaries; RuntimeBundle unpacks it on first use.
//
// Usage: york-bundle <out.ypak> <entry>...
//   name=path         one file, stored as `name`
//   prefix/=directory every regular file directly in `directory`, as prefix/<file>
//   prefix/*.ext=dir  only the files in `dir` with that extension (*.ext=dir:
//                     at the top level); a missing `dir` adds nothing
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "engine/pack/game_pack.hxx"

namespace {
    namespace fs = std::filesystem;

    std::string readAll(const fs::path &file) {
        std::ifstream stream{file, std::ios::binary};
        if (!stream) throw std::runtime_error("cannot read " + file.string());
        return {std::istreambuf_iterator<char>{stream}, {}};
    }
}

int main(const int argc, char **argv) {
    try {
        if (argc < 3) {
            std::cerr << "usage: york-bundle <out.ypak> name=path | prefix/=dir | prefix/*.ext=dir ...\n";
            return 2;
        }
        york::engine::pack::GamePack pack;
        for (int i = 2; i < argc; ++i) {
            const std::string entry{argv[i]};
            const auto equals = entry.find('=');
            if (equals == std::string::npos || equals == 0)
                throw std::runtime_error("bad entry '" + entry + "'");
            std::string name = entry.substr(0, equals);
            const fs::path source = entry.substr(equals + 1);
            std::string extension;
            if (const auto star = name.find("*."); star != std::string::npos) {
                extension = name.substr(star + 1);
                name.resize(star);
            }
            if (name.empty() || name.ends_with('/')) {
                if (!fs::is_directory(source)) {
                    // An optional set (DLLs beside the player): nothing to add.
                    if (!extension.empty()) continue;
                    throw std::runtime_error(source.string() + " is not a directory");
                }
                // Recursive: shaders/compute/*.comp sit in a subdirectory.
                for (const auto &file : fs::recursive_directory_iterator{source})
                    if (file.is_regular_file() && (extension.empty() || file.path().extension() == extension))
                        pack.put(name + file.path().lexically_relative(source).generic_string(),
                                 readAll(file.path()));
            } else {
                pack.put(name, readAll(source));
            }
        }
        // Seed 0: the bytes only depend on the inputs, so an unchanged build
        // writes an identical bundle (and the cache key stays the same).
        pack.writeTo(argv[1], 0);
        std::cout << "york-bundle: " << pack.entries().size() << " files -> " << argv[1] << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "york-bundle: " << error.what() << '\n';
        return 1;
    }
}
