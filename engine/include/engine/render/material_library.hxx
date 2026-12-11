#ifndef YORK_ENGINE_MATERIAL_LIBRARY_HXX
#define YORK_ENGINE_MATERIAL_LIBRARY_HXX

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "render/resource_id.hxx"
#include "types/scene_data.hxx"

namespace york::engine {
    class PbrMaterialStore;

    // The engine's built-in surface materials, named the way a script names
    // them (part.Material = "Wood"). Every map -- albedo, a tangent-space
    // normal, and a packed occlusion/roughness/metallic image -- is synthesised
    // from noise when the Engine starts, so a project ships grain, aggregate,
    // pores, mortar and brushed metal that all catch the light without a single
    // texture file on disk. Keep the order: buildMaterialBundle emits one
    // material per entry in this order, and MaterialLibrary binds ids by it.
    enum class SurfaceMaterial : std::uint32_t {
        Plastic,
        SmoothPlastic,
        Wood,
        Concrete,
        Asphalt,
        Metal,
        CorrodedMetal,
        Brick,
        Cobblestone,
        Sand,
        Rock,
        Slate,
        Marble,
        Grass,
        Fabric,
        Leather,
        Glass,
        Ice,
        Skin,
        // Rain-slicked surfaces: darkened and near-mirror, so street lamps and
        // neon streak across them. The city-at-night look turns on these.
        WetConcrete,
        WetAsphalt,
        Puddle,
        // Self-lit signage: an emissive map drives these, so they glow and feed
        // the bloom pass without a light of their own.
        NeonCyan,
        NeonMagenta,
        NeonWarm,
        kCount,
    };

    // Builds one VisualAssetBundle holding every SurfaceMaterial: for each, the
    // three generated images, their textures, and the SceneMaterialData that
    // wires them to the PBR shader. Pure CPU work -- hand the result to
    // Engine::loadSceneData, whose returned material ids feed MaterialLibrary.
    // `resolution` is the side length in texels of each generated map.
    [[nodiscard]] types::VisualAssetBundle buildMaterialBundle(std::uint32_t resolution = 256);

    // The named-material directory, resolved once the bundle is uploaded. Maps
    // a material name or enum to its live MaterialId and back, for scripting.
    class MaterialLibrary {
    public:
        // `ids` are the material ids Engine::loadSceneData returned, in the
        // same order buildMaterialBundle emitted them (enum order).
        void bind(const std::vector<render::MaterialId> &ids);
        [[nodiscard]] bool bound() const noexcept { return bound_; }

        // Photographic on-disk materials (assets/materials). A name found there
        // wins over the procedural material of the same name, so "Brick" is
        // the photographed brick whenever the asset set is installed.
        void setPbrStore(PbrMaterialStore *store) noexcept { pbr_ = store; }

        [[nodiscard]] std::optional<render::MaterialId> id(SurfaceMaterial material) const;
        [[nodiscard]] std::optional<render::MaterialId> id(std::string_view name) const;
        // The canonical name of a bound material id, or nullopt if the id is
        // not one of ours.
        [[nodiscard]] std::optional<std::string_view> name(render::MaterialId id) const;

        [[nodiscard]] static std::string_view name(SurfaceMaterial material) noexcept;
        [[nodiscard]] static std::optional<SurfaceMaterial> parse(std::string_view name) noexcept;

    private:
        bool bound_{false};
        PbrMaterialStore *pbr_{nullptr};
        std::array<std::optional<render::MaterialId>,
                   static_cast<std::size_t>(SurfaceMaterial::kCount)> ids_{};
    };
}

#endif // YORK_ENGINE_MATERIAL_LIBRARY_HXX
