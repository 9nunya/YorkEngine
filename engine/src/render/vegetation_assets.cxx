#include "engine/render/vegetation_assets.hxx"

#include <map>
#include <stdexcept>
#include <string>

#include <simdjson.h>

#include "assets/gltf_importer.hxx"

namespace york::engine {
    namespace vegetation {
        extern const unsigned char kBirch[];
        extern const std::size_t kBirchSize;
        extern const unsigned char kSmallTree[];
        extern const std::size_t kSmallTreeSize;
        extern const unsigned char kTreeColliders[];
        extern const std::size_t kTreeCollidersSize;
    }

    types::VisualAssetBundle loadBuiltinTree(const std::string_view id) {
        using namespace vegetation;
        if (id == "builtin:birch")
            return assets::GltfImporter{}.loadGlb(std::as_bytes(std::span{kBirch, kBirchSize}), "Birch");
        if (id == "builtin:small-tree")
            return assets::GltfImporter{}.loadGlb(std::as_bytes(std::span{kSmallTree, kSmallTreeSize}), "Small Tree");
        throw std::invalid_argument("unknown built-in tree");
    }

    std::span<const TreeCollisionModel> treeCollisionModels(const std::string_view id) {
        using namespace vegetation;
        struct Species {
            std::vector<TreeCollisionModel> variants;
            std::string legacyId;
        };
        static const auto species = [] {
            std::map<std::string, Species, std::less<>> table;
            simdjson::dom::parser parser;
            const simdjson::dom::object document =
                parser.parse(kTreeColliders, kTreeCollidersSize).get_object().value();
            const auto number = [](const simdjson::dom::element element) {
                return static_cast<float>(element.get_double().value());
            };
            const auto point = [&](const simdjson::dom::array coords) {
                return glm::vec3{number(coords.at(0).value()), number(coords.at(1).value()), number(coords.at(2).value())};
            };
            for (const auto entry : document) {
                Species item;
                item.legacyId = entry.value["id"].get_string().value();
                for (const auto variant : entry.value["variants"].get_array().value()) {
                    const auto centre = variant["centre"].get_array().value();
                    TreeCollisionModel model{.centre = {number(centre.at(0).value()), 0.0f, number(centre.at(1).value())}};
                    for (const auto capsule : variant["capsules"].get_array().value()) {
                        model.capsules.push_back({point(capsule["a"].get_array().value()),
                                                  point(capsule["b"].get_array().value()),
                                                  number(capsule["r"].value())});
                    }
                    item.variants.push_back(std::move(model));
                }
                table.emplace(std::string{entry.key}, std::move(item));
            }
            return table;
        }();
        if (id == "builtin:birch") return species.at("birch").variants;
        if (id == "builtin:small-tree") return species.at("small_tree").variants;
        for (const auto &[name, entry] : species)
            if (entry.legacyId == id) return entry.variants;
        return {};
    }
}
