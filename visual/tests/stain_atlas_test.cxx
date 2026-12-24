#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "compute/context.hxx"
#include "render/device.hxx"
#include "render/stain_atlases.hxx"
#include "render/wound_atlases.hxx"
#include "types/vertex.hxx"

// StainAtlases on a headless device (no window): a quad whose uv0 chart
// covers the middle of a 64x64 atlas takes a splat where it was hit and
// nowhere else, the update dilates the stain one texel into the gutter and
// dries it, a clear wipes it, and an atlas nobody draws is evicted. Exits
// 77 (skipped) when the machine has no Vulkan device.
namespace {
    constexpr int kSkip = 77;
    constexpr uint32_t kSize = 64;
    using namespace york;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    // The quad: model x, y in [-0.5, 0.5] at z = 0 facing +Z, uv0 in
    // [0.25, 0.75] (texels 16..47 inside the chart, the rest gutter).
    std::vector<types::Vertex> quadVertices() {
        std::vector<types::Vertex> vertices;
        for (const glm::vec2 corner : {glm::vec2{-0.5f, -0.5f}, glm::vec2{0.5f, -0.5f}, glm::vec2{0.5f, 0.5f},
                                       glm::vec2{-0.5f, 0.5f}})
            vertices.emplace_back(glm::vec3{corner, 0.0f}, glm::vec3{0.0f, 0.0f, 1.0f}, corner * 0.5f + 0.5f,
                                  glm::vec4{1.0f, 0.0f, 0.0f, 1.0f});
        return vertices;
    }

    // Model point -> the texel its uv falls in.
    glm::ivec2 texelOf(const glm::vec2 model) {
        const glm::vec2 uv = model * 0.5f + 0.5f;
        return glm::ivec2{glm::floor(uv * static_cast<float>(kSize))};
    }

    struct Readback {
        std::vector<uint8_t> color, wet, mask;
        uint32_t wetStride{1};
        [[nodiscard]] float coverage(const glm::ivec2 t) const { return color[(t.y * kSize + t.x) * 4 + 3] / 255.0f; }
        [[nodiscard]] float red(const glm::ivec2 t) const { return color[(t.y * kSize + t.x) * 4] / 255.0f; }
        [[nodiscard]] float wetness(const glm::ivec2 t) const { return wet[(t.y * kSize + t.x) * wetStride] / 255.0f; }
        [[nodiscard]] bool inChart(const glm::ivec2 t) const { return mask[t.y * kSize + t.x] > 127; }
    };

    Readback read(compute::Context &context, const render::StainAtlases &atlases, const uint64_t surface) {
        const auto images = atlases.images(surface);
        check(images.has_value() && images->resolution == kSize, "the atlas exists at its resolution");
        Readback out;
        out.wetStride = images->wetFormat == vk::Format::eR8Unorm ? 1 : 4;
        const std::array<std::pair<vk::Image, uint32_t>, 3> sources{{
            {images->color, 4}, {images->wet, out.wetStride}, {images->mask, 1},
        }};
        std::array<std::vector<uint8_t> *, 3> targets{&out.color, &out.wet, &out.mask};
        for (std::size_t i = 0; i < sources.size(); ++i) {
            const auto [image, texelBytes] = sources[i];
            compute::Buffer staging{context.device(), vk::DeviceSize{kSize} * kSize * texelBytes, compute::Memory::Readback};
            context.submitAndWait([&](const vk::CommandBuffer commands) {
                const auto &d = context.dispatcher();
                const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
                vk::ImageMemoryBarrier barrier{
                    .srcAccessMask = vk::AccessFlagBits::eShaderRead, .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                    .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal, .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                    .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                    .image = image, .subresourceRange = range,
                };
                commands.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {},
                                         0, nullptr, 0, nullptr, 1, &barrier, d);
                const vk::BufferImageCopy region{
                    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .imageExtent = {kSize, kSize, 1},
                };
                commands.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, staging.handle(), 1, &region, d);
                barrier.srcAccessMask = vk::AccessFlagBits::eTransferRead;
                barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
                barrier.oldLayout = vk::ImageLayout::eTransferSrcOptimal;
                barrier.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
                commands.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                         vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                                         {}, 0, nullptr, 0, nullptr, 1, &barrier, d);
                const vk::BufferMemoryBarrier host{
                    .srcAccessMask = vk::AccessFlagBits::eTransferWrite, .dstAccessMask = vk::AccessFlagBits::eHostRead,
                    .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                    .buffer = staging.handle(), .offset = 0, .size = vk::WholeSize,
                };
                commands.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 0,
                                         nullptr, 1, &host, 0, nullptr, d);
            });
            targets[i]->resize(staging.size());
            std::memcpy(targets[i]->data(), staging.mapped(), staging.size());
        }
        return out;
    }

    void run(render::Device &device) {
        compute::Context context{device};
        render::StainAtlases atlases{device};
        std::cout << "stain wetness format: " << vk::to_string(atlases.wetFormat()) << '\n';

        const std::vector<types::Vertex> vertices = quadVertices();
        const std::array<uint32_t, 6> indices{0, 1, 2, 0, 2, 3};
        compute::Buffer vertexBuffer{device, vertices.size() * sizeof(types::Vertex), compute::Memory::Shared};
        std::memcpy(vertexBuffer.mapped(), vertices.data(), vertices.size() * sizeof(types::Vertex));
        compute::Buffer indexBuffer{device, sizeof(indices), compute::Memory::Shared};
        std::memcpy(indexBuffer.mapped(), indices.data(), sizeof(indices));
        const std::array<types::MeshPrimitiveData, 1> primitives{{{.firstIndex = 0, .indexCount = 6}}};

        constexpr uint64_t surface = 42;
        // Model space is half a metre per model unit here: radii are metres.
        const glm::vec3 scale{2.0f, 2.0f, 2.0f};
        const glm::vec2 hit{-0.25f, -0.25f};
        const glm::vec2 edgeHit{0.47f, 0.0f};
        const std::array<render::StainImpact, 2> impacts{{
            {.localPoint = {hit, 0.001f}, .radius = 0.3f, .color = {0.5f, 0.02f, 0.03f}, .amount = 1.0f, .wetness = 1.0f},
            {.localPoint = {edgeHit, 0.001f}, .radius = 0.3f, .color = {0.5f, 0.02f, 0.03f}, .amount = 1.0f, .wetness = 1.0f},
        }};
        render::StainAtlases::Draw draw{
            .surface = surface, .resolution = kSize, .absorbency = 0.15f, .impacts = impacts, .meshKey = 1,
            .vertexBuffer = vertexBuffer.handle(), .vertexOffset = 0, .indexBuffer = indexBuffer.handle(),
            .primitives = primitives, .scale = scale,
        };
        check(atlases.sampleSet(surface) == atlases.defaultSampleSet(), "no atlas before the part is drawn");
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 0, {&draw, 1}, 0.0); });
        check(atlases.atlasCount() == 1 && atlases.sampleSet(surface) != atlases.defaultSampleSet(),
              "the first frame with the surface makes its atlas");

        const glm::ivec2 centre = texelOf(hit);
        const glm::ivec2 far = texelOf({0.3f, 0.35f});
        const glm::ivec2 lastInside{47, 32};
        const glm::ivec2 gutter{48, 32};
        const glm::ivec2 outside{50, 32};
        const Readback first = read(context, atlases, surface);
        check(first.inChart(centre) && first.inChart(lastInside) && !first.inChart(gutter) && !first.inChart({8, 8}),
              "the chart mask covers exactly the quad's uv rectangle");
        check(first.coverage(centre) > 0.5f, "the splat covers the texel it hit: " + std::to_string(first.coverage(centre)));
        check(std::abs(first.red(centre) / first.coverage(centre) - 0.5f) < 0.05f,
              "the stain colour is the impact's, premultiplied by coverage");
        check(first.coverage(far) == 0.0f, "texels far from every impact stay clean");
        check(first.wetness(centre) > 0.5f, "the fresh stain is wet");
        check(first.coverage(lastInside) > 0.0f && first.coverage(gutter) == 0.0f,
              "the splat stays inside the chart before any update");

        // A second of nothing new: the due update dilates and dries it.
        draw.impacts = {};
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 0, {&draw, 1}, 1.0); });
        const Readback second = read(context, atlases, surface);
        check(second.coverage(gutter) > 0.0f, "the update fills the gutter texel next to the chart");
        check(std::abs(second.coverage(gutter) - second.coverage(lastInside)) < 0.25f,
              "the gutter copies its in-chart neighbour");
        check(second.coverage(outside) == 0.0f, "dilation reaches one texel into the gutter only");
        check(second.wetness(centre) < first.wetness(centre),
              "drying reduces wetness: " + std::to_string(first.wetness(centre)) + " -> " +
                  std::to_string(second.wetness(centre)));
        check(second.coverage(far) == 0.0f, "one update does not carry the stain across the chart");

        // A long fight leaves dry surfaces in view. An idle atlas should
        // stop ping-ponging until a fresh impact lands on it.
        context.submitAndWait([&](const vk::CommandBuffer commands) {
            for (int step = 1; step <= 30; ++step)
                atlases.record(commands, 0, {&draw, 1}, 1.0 + step * 0.5);
        });
        check(read(context, atlases, surface).wetness(centre) == 0, "the stain dries completely");
        const auto drySet = atlases.sampleSet(surface);
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 0, {&draw, 1}, 16.5); });
        check(atlases.sampleSet(surface) == drySet, "a dry surface skips diffusion");
        draw.impacts = impacts;
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 0, {&draw, 1}, 17.0); });
        check(atlases.sampleSet(surface) != drySet && read(context, atlases, surface).wetness(centre) > 0.5f,
              "a new impact resumes diffusion");
        draw.impacts = {};

        // A clear wipes it; the atlas stays.
        draw.clear = true;
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 1, {&draw, 1}, 17.02); });
        const Readback cleared = read(context, atlases, surface);
        check(cleared.coverage(centre) == 0.0f && cleared.wetness(centre) == 0.0f, "a clear wipes the atlas");
        check(cleared.inChart(centre), "a clear keeps the chart mask");

        // A stain laid dry (a bruise, old paint) keeps its whole coverage.
        const std::array<render::StainImpact, 1> dry{{
            {.localPoint = {hit, 0.001f}, .radius = 0.3f, .color = {0.2f, 0.1f, 0.2f}, .amount = 1.0f, .wetness = 0.0f}}};
        draw.clear = false;
        draw.impacts = dry;
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 1, {&draw, 1}, 17.04); });
        const Readback laidDry = read(context, atlases, surface);
        check(laidDry.wetStride < 4 || laidDry.wet[(centre.y * kSize + centre.x) * 4 + 1] > 250, "a dry stain keeps its residue");
        draw.impacts = {};

        // Nobody draws it for longer than the eviction time: it goes.
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 2, {}, 40.0); });
        check(atlases.atlasCount() == 0 && atlases.sampleSet(surface) == atlases.defaultSampleSet(),
              "an atlas not drawn for its eviction time is evicted");
        for (uint32_t frame = 0; frame < render::StainAtlases::kSlots + 1; ++frame)
            context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, frame, {}, 41.0); });
    }
}

namespace {
    // Reads level 0 of a kSize RGBA8 image that shaders are sampling.
    std::vector<uint8_t> readMap(compute::Context &context, const vk::Image image) {
        compute::Buffer staging{context.device(), vk::DeviceSize{kSize} * kSize * 4, compute::Memory::Readback};
        context.submitAndWait([&](const vk::CommandBuffer commands) {
            const auto &d = context.dispatcher();
            vk::ImageMemoryBarrier barrier{
                .srcAccessMask = vk::AccessFlagBits::eShaderRead, .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal, .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                .image = image, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
            commands.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr,
                                     0, nullptr, 1, &barrier, d);
            const vk::BufferImageCopy region{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                             .imageExtent = {kSize, kSize, 1}};
            commands.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, staging.handle(), 1, &region, d);
            std::swap(barrier.oldLayout, barrier.newLayout);
            commands.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, 0, nullptr,
                                     0, nullptr, 1, &barrier, d);
        });
        std::vector<uint8_t> out(staging.size());
        std::memcpy(out.data(), staging.mapped(), staging.size());
        return out;
    }

    // Two quads over the same uv0 rectangle, a metre apart: a wound on the
    // first shows there, the right way up, in the gutter beside it, and never
    // on the second; no wounds, no atlas.
    void runWounds(render::Device &device) {
        compute::Context context{device};
        render::WoundAtlases atlases{device};
        std::vector<types::Vertex> vertices = quadVertices();
        const std::array<uint32_t, 6> quad{0, 1, 2, 0, 2, 3};
        compute::Buffer vertexBuffer{device, vertices.size() * sizeof(types::Vertex), compute::Memory::Shared};
        std::memcpy(vertexBuffer.mapped(), vertices.data(), vertices.size() * sizeof(types::Vertex));

        // A sheet whose left half is red-only light and right half black flesh.
        auto sheet = std::make_shared<render::WoundSheet>();
        for (types::ImageData *image : {&sheet->filter, &sheet->flesh}) {
            image->width = image->height = 16;
            image->rgbaPixels.resize(16 * 16 * 4);
        }
        for (std::size_t y = 0; y < 16; ++y)
            for (std::size_t x = 0; x < 16; ++x) {
                const std::array<uint8_t, 4> light = x < 8 ? std::array<uint8_t, 4>{255, 0, 0, 128} : std::array<uint8_t, 4>{0, 0, 0, 0};
                std::copy(light.begin(), light.end(), &sheet->filter.rgbaPixels[(y * 16 + x) * 4]);
                sheet->flesh.rgbaPixels[(y * 16 + x) * 4 + 3] = x < 8 ? 0 : 255;
            }
        auto layer = std::make_shared<render::WoundLayer>();
        layer->surface = 7;
        layer->revision = 1;
        layer->sheet = sheet;
        layer->surfaces.resize(2);
        layer->surfaces[0] = {.resolution = kSize,
            .marks = {{.centre = {0.0f, 0.0f, 0.0f}, .halfSize = {3.0f, 0.5f}, .across = {1, 0, 0}, .down = {0, -1, 0}, .depth = 0.5f,
                       .wetness = 1.0f, .relief = 0.016f}},
            .indices = {quad.begin(), quad.end()}};
        const render::WoundAtlases::Draw draw{.layer = layer, .vertexBuffer = vertexBuffer.handle(), .scale = glm::vec3{2.0f}};
        check(atlases.sampleSet(7, 0) == atlases.defaultSampleSet(), "no wound atlas before it is drawn");
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 0, {&draw, 1}, 0.0); });
        check(atlases.atlasCount() == 1 && atlases.sampleSet(7, 0) != atlases.defaultSampleSet(), "the wounded primitive has an atlas");
        check(atlases.sampleSet(7, 1) == atlases.defaultSampleSet(), "the other primitive, over the same uvs, has none");
        const auto [filterImage, fleshImage] = atlases.images(7, 0);
        const auto filter = readMap(context, filterImage), flesh = readMap(context, fleshImage);
        const auto at = [](const std::vector<uint8_t> &map, const glm::ivec2 t) { return &map[(t.y * kSize + t.x) * 4]; };
        const uint8_t *left = at(filter, {24, 32}), *right = at(filter, {40, 32});
        check(left[0] > 250 && left[1] < 10 && left[3] > 120 && left[3] < 136, "the left of the cell filters the light to red, flat");
        check(right[0] < 10 && right[3] < 8 && at(flesh, {40, 32})[3] > 250, "the right is covered, deep and wet");
        check(at(filter, {24, 20})[1] > 250 && at(filter, {24, 20})[0] > 250, "the skin beyond the cell is untouched");
        check(at(filter, {15, 32})[1] < 10 && at(filter, {12, 32})[1] > 250, "the gutter next to the chart is filled, no further");
        const auto set = atlases.sampleSet(7, 0);
        context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, 1, {&draw, 1}, 1.0); });
        check(atlases.sampleSet(7, 0) == set && readMap(context, filterImage) == filter, "nothing changes until the layer does");
        auto healed = std::make_shared<render::WoundLayer>(*layer);
        healed->revision = 2;
        healed->surfaces[0].marks.clear();
        const render::WoundAtlases::Draw after{.layer = healed, .vertexBuffer = vertexBuffer.handle(), .scale = glm::vec3{2.0f}};
        for (uint32_t frame = 0; frame < render::WoundAtlases::kSlots + 1; ++frame)
            context.submitAndWait([&](const vk::CommandBuffer commands) { atlases.record(commands, frame, {&after, 1}, 2.0); });
        check(atlases.atlasCount() == 0 && atlases.sampleSet(7, 0) == atlases.defaultSampleSet(), "healed, it has none");
    }
}

int main() {
    std::unique_ptr<render::Device> device;
    try {
        device = std::make_unique<render::Device>();
        device->initialize();
    } catch (const std::exception &error) {
        std::cerr << "no headless Vulkan device, skipping: " << error.what() << '\n';
        return kSkip;
    }
    try {
        run(*device);
        runWounds(*device);
        std::cout << "stain atlas tests passed\n";
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
