#include "compute/kernels.hxx"

#include <array>

namespace york::compute {
    std::span<const render::ShaderMeta> kernelShaders() {
        using render::ShaderStage;
        static const std::array<render::ShaderMeta, 27> kernels{{
            {ShaderStage::Compute, "compute/scan_reduce.comp"},
            {ShaderStage::Compute, "compute/scan_block.comp"},
            {ShaderStage::Compute, "compute/radix_histogram.comp"},
            {ShaderStage::Compute, "compute/radix_scatter.comp"},
            {ShaderStage::Compute, "compute/hash_keys.comp"},
            {ShaderStage::Compute, "compute/hash_ranges.comp"},
            {ShaderStage::Compute, "compute/skin.comp"},             // Renderer::recordSkinning
            {ShaderStage::Compute, "compute/fluid_points.comp"},     // render/fluid_anisotropy.hxx
            {ShaderStage::Compute, "compute/fluid_anisotropy.comp"},
            // The stain atlas update (render/stain_atlases.hxx): image
            // kernels the renderer builds itself, R8 and RGBA8 wetness.
            {ShaderStage::Compute, "stain/update.comp"},
            {ShaderStage::Compute, "stain/update_rgba8.comp"},
            // The MLS-MPM liquid solver (fluid/mpm_solver.hxx).
            {ShaderStage::Compute, "mpm/emit.comp"},
            {ShaderStage::Compute, "mpm/keys.comp"},
            {ShaderStage::Compute, "mpm/gather.comp"},
            {ShaderStage::Compute, "mpm/p2g.comp"},
            {ShaderStage::Compute, "mpm/grid.comp"},
            {ShaderStage::Compute, "mpm/g2p.comp"},
            // Its spray tier.
            {ShaderStage::Compute, "mpm/spray_keys.comp"},
            {ShaderStage::Compute, "mpm/spray_gather.comp"},
            {ShaderStage::Compute, "mpm/spray_pair.comp"},
            {ShaderStage::Compute, "mpm/spray_step.comp"},
            // The surface liquid layer (fluid/surface_layer.hxx).
            {ShaderStage::Compute, "surface/deposit.comp"},
            {ShaderStage::Compute, "surface/bed.comp"},
            {ShaderStage::Compute, "surface/flux.comp"},
            {ShaderStage::Compute, "surface/update.comp"},
            {ShaderStage::Compute, "surface/collect.comp"},
            {ShaderStage::Compute, "surface/remap.comp"},
        }};
        return kernels;
    }
}
