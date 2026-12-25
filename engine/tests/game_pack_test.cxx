#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "assets/image_decode.hxx"
#include "engine/assets/asset_ids.hxx"
#include "engine/pack/cooked_assets.hxx"
#include "engine/pack/game_pack.hxx"

namespace {
    namespace fs = std::filesystem;
    using namespace york::engine::pack;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }
}

// The game pack and asset cooker: round-trip, obfuscation (no readable
// content in the bytes), reading a pack appended to a larger file, and the
// cooked VisualAssetBundle keeping its meshes, materials and images.
int main() {
    try {
        GamePack pack;
        pack.put(std::string{kMetaEntry}, encodeMeta({"Secret Game", "main.luau", "scene/Arena"}));
        pack.put(std::string{kLuauPrefix} + "main.luau", std::string("\x00\x01\x02 bytecode \xff", 13));
        pack.put(std::string{kShaderPrefix} + "standard.vert", "SPIRVWORDS");
        pack.put(std::string{kScenePrefix} + "Arena", R"({"format":"york.scene","schemaVersion":1,"instances":[]})");

        york::types::VisualAssetBundle bundle;
        bundle.name = "robot";
        york::types::MeshData mesh;
        mesh.vertices.push_back(york::types::Vertex{{1, 2, 3}, {0, 1, 0}, {0.25f, 0.5f}, {1, 0, 0, 1}});
        mesh.vertices.push_back(york::types::Vertex{{4, 5, 6}, {1, 0, 0}, {0.75f, 0.5f}, {0, 1, 0, 1}});
        mesh.indices = {0, 1, 0};
        mesh.primitives.push_back({.firstIndex = 0, .indexCount = 3, .materialIndex = 1u});
        bundle.meshes.push_back(mesh);
        york::types::SceneMaterialData material;
        material.name = "steel";
        material.baseColorFactor = {0.1f, 0.2f, 0.3f, 1.0f};
        material.baseColorTextureIndex = 0u;
        material.doubleSided = true;
        material.alphaMode = york::types::MaterialAlphaMode::Blend;
        bundle.materials.push_back(material);
        york::types::ImageData image;
        image.name = "albedo";
        image.width = 2;
        image.height = 1;
        image.rgbaPixels = {10, 20, 30, 40, 50, 60, 70, 80};
        bundle.images.push_back(image);
        pack.put(std::string{kMeshPrefix} + "robot-id", cookBundle(bundle));

        // Obfuscation: readable strings must not survive encoding.
        const std::string encoded = pack.encode(0x1234'5678'9ABC'DEF0ull);
        for (const char *secret : {"main.luau", "SPIRVWORDS", "Secret Game", "robot", "steel", "york.scene"})
            check(encoded.find(secret) == std::string::npos, std::string{"pack leaked "} + secret);

        // Appended to a larger file (a stand-in executable), read back.
        const fs::path file = fs::temp_directory_path() / "york-pack-test.bin";
        {
            std::ofstream stream{file, std::ios::binary};
            const std::string filler(10000, '\x7F');
            stream.write(filler.data(), static_cast<std::streamsize>(filler.size()));
        }
        pack.appendTo(file, 0xCAFEBABEull);
        const auto loaded = GamePack::readFrom(file);
        check(loaded.has_value(), "appended pack was not found");
        check(fs::file_size(file) == 10000 + pack.tailSize(), "tailSize is what appendTo adds");
        check(pack.encodeTail(10000, 1).size() == pack.tailSize(), "encodeTail and tailSize agree");
        check(loaded->names() == pack.names() && !loaded->contains("nothing") && !loaded->read("nothing") &&
              loaded->size(std::string{kShaderPrefix} + "standard.vert") == 10, "index round-trip");

        // From several threads at once, each entry is still its own.
        std::atomic<int> wrong{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t)
            readers.emplace_back([&] {
                for (int i = 0; i < 50; ++i)
                    for (const std::string &name : pack.names())
                        if (loaded->read(name) != pack.read(name)) ++wrong;
            });
        for (std::thread &reader : readers) reader.join();
        check(wrong == 0, "concurrent reads");

        // The same bytes held in memory.
        const GamePack decoded = GamePack::decode(encoded);
        for (const std::string &name : pack.names())
            check(decoded.read(name) == pack.read(name), "in-memory round-trip of " + name);

        // Cut short, it says so instead of giving out garbage.
        for (const std::size_t kept : {std::size_t{4}, std::size_t{23}, std::size_t{30}, encoded.size() / 2, encoded.size() - 1}) {
            const fs::path cut = fs::temp_directory_path() / "york-pack-cut.bin";
            std::ofstream{cut, std::ios::binary}.write(encoded.data(), static_cast<std::streamsize>(kept));
            bool threw = false;
            try { (void)GamePack::readFrom(cut); } catch (const std::exception &) { threw = true; }
            fs::remove(cut);
            check(threw, "a truncated pack must be refused");
        }

        // Onto its own file it is refused, with the file left as it was.
        const auto sizeBefore = fs::file_size(file);
        bool protectedFile = false;
        try { loaded->writeTo(file, 1); } catch (const std::exception &) { protectedFile = true; }
        check(protectedFile && fs::file_size(file) == sizeBefore, "a pack must not overwrite its own file");
        const fs::path copy = fs::temp_directory_path() / "york-pack-copy.bin";
        loaded->writeTo(copy, 2);
        check(GamePack::readFrom(copy)->read(kMetaEntry) == pack.read(kMetaEntry), "a copy elsewhere is fine");
        // Once the file cannot be read, read() throws and warm() just returns.
        const auto gone = GamePack::readFrom(copy);
        const std::atomic<bool> stop{false};
        gone->warm(kMetaEntry, stop);
        fs::remove(copy);
        gone->warm(kMetaEntry, stop);
        gone->warm("nothing", stop);
        bool unreadable = false;
        try { (void)gone->read(kMetaEntry); } catch (const std::exception &) { unreadable = true; }
        check(unreadable, "an unreadable entry must be an error");

        const auto meta = decodeMeta(loaded->read(kMetaEntry).value());
        check(meta.name == "Secret Game" && meta.entryModule == "main.luau" && meta.startupScene == "scene/Arena",
              "meta round-trip");
        check(loaded->read(std::string{kLuauPrefix} + "main.luau") == std::string("\x00\x01\x02 bytecode \xff", 13),
              "bytecode round-trip (with embedded nulls)");
        check(loaded->read(std::string{kShaderPrefix} + "standard.vert") == "SPIRVWORDS", "shader round-trip");

        const auto back = readBundle(loaded->read(std::string{kMeshPrefix} + "robot-id").value());
        check(back.name == "robot" && back.meshes.size() == 1 && back.meshes[0].vertices.size() == 2,
              "cooked mesh round-trip");
        check(back.meshes[0].vertices[1].position == glm::vec3(4, 5, 6), "vertex data preserved");
        check(back.meshes[0].primitives[0].materialIndex.value() == 1, "primitive material index preserved");
        check(back.materials[0].name == "steel" && back.materials[0].doubleSided &&
              back.materials[0].baseColorTextureIndex.value() == 0 &&
              back.materials[0].alphaMode == york::types::MaterialAlphaMode::Blend, "material preserved");
        check(back.images[0].rgbaPixels.size() == 8 && back.images[0].width == 2 && back.images[0].rgbaPixels[4] == 50,
              "image pixels preserved");

        fs::remove(file);

        // An image file is packed as it is and decoded by the reader: the same
        // pixels as decoding it directly, and a bad one is an error.
        const std::string tga = std::string("\0\0\2\0\0\0\0\0\0\0\0\0\2\0\1\0\x20\x28", 18) + "BGRAbgra";
        const std::vector<std::uint8_t> file32{tga.begin(), tga.end()};
        york::types::VisualAssetBundle pictured;
        for (int i = 0; i < 9; ++i)
            pictured.images.push_back({.name = "p" + std::to_string(i), .encoded = file32});
        pictured.images.push_back(image);
        york::assets::decodeImages(pictured.images, york::assets::ImageStorage::Encoded);
        check(pictured.images[0].encoded == file32 && pictured.images[0].rgbaPixels.empty() &&
              pictured.images[0].width == 2, "Encoded storage keeps the file");
        float last = 0.0f;
        std::mutex lastMutex;
        const auto unpacked = readBundle(cookBundle(pictured), [&](const float done) {
            const std::scoped_lock lock{lastMutex};
            last = std::max(last, done);
        });
        const auto direct = york::assets::decodeImage("p", {}, file32);
        check(direct.rgbaPixels == std::vector<std::uint8_t>{'R', 'G', 'B', 'A', 'r', 'g', 'b', 'a'}, "test image decodes");
        for (int i = 0; i < 9; ++i)
            check(unpacked.images[i].rgbaPixels == direct.rgbaPixels && unpacked.images[i].encoded.empty(),
                  "encoded image decodes to the same pixels");
        check(unpacked.images[9].rgbaPixels == image.rgbaPixels, "raw pixels beside encoded ones");
        check(last == 1.0f, "decoding reports its progress");
        pictured.images[4].encoded = {1, 2, 3};
        bool refused = false;
        try { (void)readBundle(cookBundle(pictured)); } catch (const std::exception &) { refused = true; }
        check(refused, "a broken image must be an error");

        // IDs written in one piece are loaded ahead; one built from parts is not.
        york::engine::AssetIds ids;
        york::engine::collectAssetIds(R"(a("0025ba97-3ff0-4d3b-a3d0-6319aa9a37e5") b("1ea406fd-92df-" .. "458d-856b-b300b607c1e9"))", ids);
        check(ids == york::engine::AssetIds{"0025ba97-3ff0-4d3b-a3d0-6319aa9a37e5"}, "asset IDs in scripts");

        // A plain file with no pack returns nothing rather than throwing.
        const fs::path plain = fs::temp_directory_path() / "york-pack-none.bin";
        { std::ofstream{plain, std::ios::binary} << "not a pack"; }
        check(!GamePack::readFrom(plain).has_value(), "a non-pack file must return nothing");
        { std::ofstream{plain, std::ios::binary} << "YP"; }
        check(!GamePack::readFrom(plain).has_value(), "nor must a very short one");
        fs::remove(plain);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "game pack ok\n";
    return 0;
}
