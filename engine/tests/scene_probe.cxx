// Authoring helper, not a pass/fail test.
//
//   SceneProbe terrain <size> <resolution> <height> <hillScale> <seed> <flatRadius> <x z>...
//       Prints the engine's own terrain height at each (x, z), one per line,
//       so a scene generator can sit props on the ground exactly.
//   SceneProbe check <scene.yorkscene>...
//   SceneProbe gltf <file.gltf>...
//       Loads each model with the real importer and prints meshes, triangles,
//       materials, images and the bounding box (min/max, model units).
//   SceneProbe check <scene.yorkscene>...
//       Parses each scene with the real reader and prints its instance counts
//       and every warning (unknown properties, dangling references). Exits 1
//       if any scene fails to parse or produces a warning.
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>

#include <algorithm>
#include <limits>

#include "assets/gltf_importer.hxx"
#include "engine/core/instance.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/scene/scene_document.hxx"

namespace {
    using namespace york::engine;

    void count(const Instance &instance, std::map<std::string, int> &classes) {
        ++classes[std::string{reflection::Registry::instance().className(instance)}];
        for (const Instance *child : instance.children())
            count(*child, classes);
    }

    int terrain(int argc, char **argv) {
        if (argc < 9 || (argc - 8) % 2 != 0) {
            std::cerr << "usage: SceneProbe terrain size resolution height hillScale seed flatRadius x z...\n";
            return 2;
        }
        TerrainInstance t;
        t.setSize(std::strtof(argv[2], nullptr));
        t.setResolution(std::atoi(argv[3]));
        t.setHeight(std::strtof(argv[4], nullptr));
        t.setHillScale(std::strtof(argv[5], nullptr));
        t.setSeed(std::atoi(argv[6]));
        t.setFlatRadius(std::strtof(argv[7], nullptr));
        for (int i = 8; i + 1 < argc; i += 2)
            std::cout << t.heightAt(std::strtof(argv[i], nullptr), std::strtof(argv[i + 1], nullptr)) << '\n';
        return 0;
    }

    int gltf(int argc, char **argv) {
        int failures = 0;
        for (int i = 2; i < argc; ++i) {
            try {
                const auto bundle = york::assets::GltfImporter{}.load(argv[i]);
                std::size_t triangles = 0, vertices = 0;
                glm::vec3 lo{std::numeric_limits<float>::max()}, hi{std::numeric_limits<float>::lowest()};
                for (const auto &mesh : bundle.meshes) {
                    triangles += mesh.indices.size() / 3;
                    vertices += mesh.vertices.size();
                    for (const auto &v : mesh.vertices) {
                        lo = glm::min(lo, v.position);
                        hi = glm::max(hi, v.position);
                    }
                }
                std::cout << std::filesystem::path(argv[i]).filename().string() << ": meshes " << bundle.meshes.size()
                          << " objects " << bundle.objects.size() << " tris " << triangles << " materials "
                          << bundle.materials.size() << " images " << bundle.images.size() << " bounds ["
                          << lo.x << ' ' << lo.y << ' ' << lo.z << "] .. [" << hi.x << ' ' << hi.y << ' ' << hi.z << "]\n";
            } catch (const std::exception &error) {
                std::cout << argv[i] << ": FAILED: " << error.what() << '\n';
                ++failures;
            }
        }
        return failures == 0 ? 0 : 1;
    }

    int check(int argc, char **argv) {
        int failures = 0;
        for (int i = 2; i < argc; ++i) {
            try {
                const std::string json = scene::readFile(argv[i]);
                const scene::ParsedScene parsed = scene::parse(json, {});
                std::map<std::string, int> classes;
                for (const auto &root : parsed.roots)
                    count(*root, classes);
                std::cout << std::filesystem::path(argv[i]).filename().string() << ": ";
                for (const auto &[name, n] : classes)
                    std::cout << name << " x" << n << "  ";
                std::cout << '\n';
                for (const std::string &warning : parsed.warnings) {
                    std::cout << "  warning: " << warning << '\n';
                    ++failures;
                }
            } catch (const std::exception &error) {
                std::cout << argv[i] << ": FAILED: " << error.what() << '\n';
                ++failures;
            }
        }
        return failures == 0 ? 0 : 1;
    }
}

int main(int argc, char **argv) {
    if (argc >= 2 && std::string{argv[1]} == "terrain") return terrain(argc, argv);
    if (argc >= 3 && std::string{argv[1]} == "check") return check(argc, argv);
    if (argc >= 3 && std::string{argv[1]} == "gltf") return gltf(argc, argv);
    std::cerr << "usage: SceneProbe terrain ... | SceneProbe check <scene>... | SceneProbe gltf <file>...\n";
    return 2;
}
