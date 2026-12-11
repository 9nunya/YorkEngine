#ifndef YORK_ENGINE_TERRAIN_SURFACE_HXX
#define YORK_ENGINE_TERRAIN_SURFACE_HXX

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>

#include <glm/glm.hpp>

#include "types/scene_data.hxx"

namespace york::engine {
    // The Terrain's ground: eight layers, one per role (grass, dry grass,
    // dirt, damp ground, scree, rock, cliff, peak), each a photographic
    // material from assets/materials (tools/fetch_assets.py) or, when that is
    // not on disk, a procedural stand-in of the same role.
    //
    // The layers are packed into three atlases (kColumns x kRows cells):
    // base colour (sRGB); normal (+Y) with the height field in alpha; and
    // R occlusion, G roughness. Each cell is the layer's square image plus a
    // border of `padFor(size)` texels copied from its opposite edges, so a
    // filter that reaches across a repeat's seam reads the right neighbours
    // instead of the next cell. standard.frag (material mode 4) wraps inside
    // the cells, blends the layers by slope, baked coverage and height, and
    // projects rock and cliff from three sides.
    class TerrainSurface {
    public:
        static constexpr std::uint32_t kLayers = 8;
        static constexpr std::uint32_t kColumns = 4;
        static constexpr std::uint32_t kRows = 2;
        // Floats the shader's layer table takes (the material's five UV
        // transforms: ten vec4s).
        static constexpr std::size_t kParamVectors = 10;

        enum Role : std::uint32_t { Grass, DryGrass, Dirt, Damp, Scree, Rock, Cliff, Peak };
        using LayerNames = std::array<std::string, kLayers>;

        // Default material per role.
        [[nodiscard]] static const LayerNames &defaultLayers();

        struct Layer {
            std::string material;      // the name asked for
            bool photographic{false};  // false: procedural stand-in
            float tileMetres{2.0f};
            float normalStrength{1.0f};
            bool triplanar{false};     // rock and cliff: projected from three sides
        };

        struct Built {
            types::VisualAssetBundle bundle;  // three atlases + one material
            std::array<Layer, kLayers> layers;
            std::uint32_t layerSize{};
        };

        // Border texels around a cell of side `layerSize`: wide enough that
        // mip `maxLod(layerSize)` still has two texels of it.
        [[nodiscard]] static std::uint32_t padFor(std::uint32_t layerSize) noexcept;
        [[nodiscard]] static std::uint32_t cellFor(std::uint32_t layerSize) noexcept {
            return layerSize + 2u * padFor(layerSize);
        }
        // The coarsest mip the shader may sample before the border runs out.
        [[nodiscard]] static float maxLod(std::uint32_t layerSize) noexcept;

        // Copies a square `layer` image (side `size`) into cell `index` of
        // `atlas` (kColumns x kRows cells of cellFor(size)), with a border
        // of padFor(size) texels wrapped from the opposite edges.
        static void packCell(const types::ImageData &layer, types::ImageData &atlas, std::uint32_t index);

        // The shader's layer table:
        //   [0],[1] metres per repeat, layers 0-3 / 4-7
        //   [2],[3] 1 = triplanar
        //   [4],[5] normal strength
        //   [6]     columns, rows, border share of a cell, max lod
        //   [7]     height-blend depth, brightness variation, broad scale, broad mix
        //   [8]     broad mix starts / is full (metres from the camera)
        [[nodiscard]] static std::array<glm::vec4, kParamVectors> shaderParams(
            const std::array<Layer, kLayers> &layers, std::uint32_t layerSize);

        // Decodes, resizes and packs the eight layers (blocking: run it off
        // the main thread). `photographic` false skips the disk and builds
        // every layer procedurally (fast; also YORK_PROCEDURAL_MATERIALS=1).
        [[nodiscard]] static Built build(const std::filesystem::path &assetRoot, const LayerNames &names,
                                         std::uint32_t layerSize, bool photographic);

        // Side of each layer in the atlas: YORK_TERRAIN_LAYER_RES (power of
        // two, 128-2048), else 1024.
        [[nodiscard]] static std::uint32_t configuredLayerSize();
    };
}

#endif // YORK_ENGINE_TERRAIN_SURFACE_HXX
