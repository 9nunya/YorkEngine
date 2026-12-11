#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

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
        fs::remove(file);
        check(loaded.has_value(), "appended pack was not found");

        const auto meta = decodeMeta(*loaded->find(kMetaEntry));
        check(meta.name == "Secret Game" && meta.entryModule == "main.luau" && meta.startupScene == "scene/Arena",
              "meta round-trip");
        check(*loaded->find(std::string{kLuauPrefix} + "main.luau") == std::string("\x00\x01\x02 bytecode \xff", 13),
              "bytecode round-trip (with embedded nulls)");
        check(*loaded->find(std::string{kShaderPrefix} + "standard.vert") == "SPIRVWORDS", "shader round-trip");

        const auto back = readBundle(*loaded->find(std::string{kMeshPrefix} + "robot-id"));
        check(back.name == "robot" && back.meshes.size() == 1 && back.meshes[0].vertices.size() == 2,
              "cooked mesh round-trip");
        check(back.meshes[0].vertices[1].position == glm::vec3(4, 5, 6), "vertex data preserved");
        check(back.meshes[0].primitives[0].materialIndex.value() == 1, "primitive material index preserved");
        check(back.materials[0].name == "steel" && back.materials[0].doubleSided &&
              back.materials[0].baseColorTextureIndex.value() == 0 &&
              back.materials[0].alphaMode == york::types::MaterialAlphaMode::Blend, "material preserved");
        check(back.images[0].rgbaPixels.size() == 8 && back.images[0].width == 2 && back.images[0].rgbaPixels[4] == 50,
              "image pixels preserved");

        // A plain file with no pack returns nothing rather than throwing.
        const fs::path plain = fs::temp_directory_path() / "york-pack-none.bin";
        { std::ofstream{plain, std::ios::binary} << "not a pack"; }
        check(!GamePack::readFrom(plain).has_value(), "a non-pack file must return nothing");
        fs::remove(plain);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "game pack ok\n";
    return 0;
}
