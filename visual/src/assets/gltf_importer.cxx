#include "assets/gltf_importer.hxx"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <fastgltf/core.hpp>
#include <fastgltf/glm_element_traits.hpp>
#include <fastgltf/tools.hpp>
#include <meshoptimizer.h>
#include <simdjson.h>

#include <draco/attributes/geometry_attribute.h>
#include <draco/attributes/point_attribute.h>
#include <draco/compression/decode.h>
#include <draco/core/decoder_buffer.h>
#include <draco/mesh/mesh.h>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "assets/default_camera.hxx"
#include "assets/image_decode.hxx"

namespace york::assets {
    namespace {
        template<class... Ts>
        struct Overloaded : Ts... { using Ts::operator()...; };
        template<class... Ts>
        Overloaded(Ts...) -> Overloaded<Ts...>;

        constexpr uint32_t kMaxSceneIndex = std::numeric_limits<uint32_t>::max();

        [[nodiscard]] std::string fallbackName(const std::string &name,
                                               const std::string &fallback) {
            return name.empty() ? fallback : name;
        }

        [[nodiscard]] std::string mimeTypeName(const fastgltf::MimeType mimeType) {
            switch (mimeType) {
                case fastgltf::MimeType::JPEG: return "image/jpeg";
                case fastgltf::MimeType::PNG: return "image/png";
                case fastgltf::MimeType::KTX2: return "image/ktx2";
                case fastgltf::MimeType::DDS: return "image/vnd-ms.dds";
                case fastgltf::MimeType::WEBP: return "image/webp";
                case fastgltf::MimeType::AVIF: return "image/avif";
                case fastgltf::MimeType::GltfBuffer: return "model/gltf-binary";
                case fastgltf::MimeType::OctetStream: return "application/octet-stream";
                case fastgltf::MimeType::None: return "application/octet-stream";
            }
            return "application/octet-stream";
        }

        [[nodiscard]] std::span<const std::byte> bufferBytes(const fastgltf::Buffer &buffer) {
            return std::visit(Overloaded{
                [](const fastgltf::sources::Array &source) -> std::span<const std::byte> {
                    return {source.bytes.data(), source.bytes.size()};
                },
                [](const fastgltf::sources::Vector &source) -> std::span<const std::byte> {
                    return source.bytes;
                },
                [](const fastgltf::sources::ByteView &source) -> std::span<const std::byte> {
                    return source.bytes;
                },
                [](const auto &) -> std::span<const std::byte> {
                    throw std::runtime_error("glTF buffer data was not loaded into memory");
                },
            }, buffer.data);
        }

        [[nodiscard]] std::span<const std::byte> checkedSubspan(
            const std::span<const std::byte> bytes,
            const size_t offset,
            const size_t size,
            const std::string_view what) {
            if (offset > bytes.size() || size > bytes.size() - offset)
                throw std::runtime_error("glTF " + std::string{what} + " lies outside its buffer");
            return bytes.subspan(offset, size);
        }

        class BufferViewData {
        public:
            explicit BufferViewData(const fastgltf::Asset &asset)
                : asset_(asset), decoded_(asset.bufferViews.size()) {
                for (size_t index = 0; index < asset_.bufferViews.size(); ++index)
                    decodeView(index);
            }

            [[nodiscard]] std::span<const std::byte> operator()(
                const fastgltf::Asset &asset,
                const size_t viewIndex) const {
                if (&asset != &asset_ || viewIndex >= asset_.bufferViews.size())
                    throw std::runtime_error("glTF accessor refers to an invalid buffer view");
                if (!decoded_[viewIndex].empty())
                    return decoded_[viewIndex];
                const auto &view = asset_.bufferViews[viewIndex];
                return checkedSubspan(bufferBytes(asset_.buffers.at(view.bufferIndex)),
                                      view.byteOffset, view.byteLength, "buffer view");
            }

        private:
            const fastgltf::Asset &asset_;
            std::vector<std::vector<std::byte>> decoded_;

            void decodeView(const size_t viewIndex) {
                const auto &view = asset_.bufferViews[viewIndex];
                if (!view.meshoptCompression)
                    return;

                const auto &compression = *view.meshoptCompression;
                if (compression.bufferIndex >= asset_.buffers.size())
                    throw std::runtime_error("EXT_meshopt_compression refers to an invalid buffer");
                if (compression.count == 0 || compression.byteStride == 0 ||
                    compression.count > std::numeric_limits<size_t>::max() / compression.byteStride)
                    throw std::runtime_error("EXT_meshopt_compression has an invalid decoded size");

                const size_t decodedSize = compression.count * compression.byteStride;
                if (decodedSize != view.byteLength)
                    throw std::runtime_error("EXT_meshopt_compression decoded size does not match its buffer view");
                const auto compressedBytes = checkedSubspan(
                    bufferBytes(asset_.buffers[compression.bufferIndex]),
                    compression.byteOffset, compression.byteLength,
                    "EXT_meshopt_compression payload");
                auto &output = decoded_[viewIndex];
                output.resize(decodedSize);
                const auto *input = reinterpret_cast<const unsigned char *>(compressedBytes.data());
                int result = -1;

                switch (compression.mode) {
                    case fastgltf::MeshoptCompressionMode::Attributes:
                        result = meshopt_decodeVertexBuffer(
                            output.data(), compression.count, compression.byteStride,
                            input, compressedBytes.size());
                        break;
                    case fastgltf::MeshoptCompressionMode::Triangles:
                        result = meshopt_decodeIndexBuffer(
                            output.data(), compression.count, compression.byteStride,
                            input, compressedBytes.size());
                        break;
                    case fastgltf::MeshoptCompressionMode::Indices:
                        result = meshopt_decodeIndexSequence(
                            output.data(), compression.count, compression.byteStride,
                            input, compressedBytes.size());
                        break;
                }
                if (result != 0)
                    throw std::runtime_error("failed to decode EXT_meshopt_compression buffer view");

                switch (compression.filter) {
                    case fastgltf::MeshoptCompressionFilter::None:
                        break;
                    case fastgltf::MeshoptCompressionFilter::Octahedral:
                        meshopt_decodeFilterOct(output.data(), compression.count, compression.byteStride);
                        break;
                    case fastgltf::MeshoptCompressionFilter::Quaternion:
                        meshopt_decodeFilterQuat(output.data(), compression.count, compression.byteStride);
                        break;
                    case fastgltf::MeshoptCompressionFilter::Exponential:
                        meshopt_decodeFilterExp(output.data(), compression.count, compression.byteStride);
                        break;
                    case fastgltf::MeshoptCompressionFilter::Color:
                        meshopt_decodeFilterColor(output.data(), compression.count, compression.byteStride);
                        break;
                }
            }
        };

        [[nodiscard]] std::span<const std::byte> imageBytes(
            const fastgltf::Asset &asset,
            const fastgltf::Image &image,
            const BufferViewData &bufferViewData) {
            return std::visit(Overloaded{
                [&](const fastgltf::sources::BufferView &source) {
                    const auto &view = asset.bufferViews.at(source.bufferViewIndex);
                    return bufferViewData(asset, source.bufferViewIndex).first(view.byteLength);
                },
                [](const fastgltf::sources::Array &source) -> std::span<const std::byte> {
                    return {source.bytes.data(), source.bytes.size()};
                },
                [](const fastgltf::sources::Vector &source) -> std::span<const std::byte> {
                    return source.bytes;
                },
                [](const fastgltf::sources::ByteView &source) -> std::span<const std::byte> {
                    return source.bytes;
                },
                [](const auto &) -> std::span<const std::byte> {
                    throw std::runtime_error("glTF image URI was not loaded as local image data");
                },
            }, image.data);
        }

        [[nodiscard]] fastgltf::MimeType imageMimeType(const fastgltf::Image &image) {
            return std::visit(Overloaded{
                [](const fastgltf::sources::BufferView &source) { return source.mimeType; },
                [](const fastgltf::sources::Array &source) { return source.mimeType; },
                [](const fastgltf::sources::Vector &source) { return source.mimeType; },
                [](const fastgltf::sources::ByteView &source) { return source.mimeType; },
                [](const fastgltf::sources::URI &source) { return source.mimeType; },
                [](const auto &) { return fastgltf::MimeType::None; },
            }, image.data);
        }

        [[nodiscard]] uint32_t narrowIndex(const size_t index, const std::string_view what) {
            if (index > kMaxSceneIndex)
                throw std::length_error("glTF " + std::string{what} + " index exceeds renderer limits");
            return static_cast<uint32_t>(index);
        }

        [[nodiscard]] types::TextureFilter readFilter(
            const fastgltf::Filter filter,
            const types::TextureFilter fallback) {
            switch (filter) {
                case fastgltf::Filter::Nearest: return types::TextureFilter::Nearest;
                case fastgltf::Filter::Linear: return types::TextureFilter::Linear;
                case fastgltf::Filter::NearestMipMapNearest: return types::TextureFilter::NearestMipmapNearest;
                case fastgltf::Filter::LinearMipMapNearest: return types::TextureFilter::LinearMipmapNearest;
                case fastgltf::Filter::NearestMipMapLinear: return types::TextureFilter::NearestMipmapLinear;
                case fastgltf::Filter::LinearMipMapLinear: return types::TextureFilter::LinearMipmapLinear;
            }
            return fallback;
        }

        [[nodiscard]] types::TextureWrap readWrap(const fastgltf::Wrap wrap) {
            switch (wrap) {
                case fastgltf::Wrap::ClampToEdge: return types::TextureWrap::ClampToEdge;
                case fastgltf::Wrap::MirroredRepeat: return types::TextureWrap::MirroredRepeat;
                case fastgltf::Wrap::Repeat: return types::TextureWrap::Repeat;
            }
            return types::TextureWrap::Repeat;
        }

        [[nodiscard]] glm::vec4 toGlm(const fastgltf::math::nvec4 &value) {
            return {static_cast<float>(value[0]), static_cast<float>(value[1]),
                    static_cast<float>(value[2]), static_cast<float>(value[3])};
        }

        [[nodiscard]] glm::vec3 toGlm(const fastgltf::math::nvec3 &value) {
            return {static_cast<float>(value[0]), static_cast<float>(value[1]),
                    static_cast<float>(value[2])};
        }

        void readTextureInfo(
            const fastgltf::TextureInfo &textureInfo,
            std::optional<uint32_t> &textureIndex,
            uint32_t &texCoord,
            types::TextureUvTransform &uvTransform) {
            size_t selectedTexCoord = textureInfo.texCoordIndex;
            if (textureInfo.transform) {
                const auto &transform = *textureInfo.transform;
                uvTransform.offset = {static_cast<float>(transform.uvOffset[0]),
                                      static_cast<float>(transform.uvOffset[1])};
                uvTransform.scale = {static_cast<float>(transform.uvScale[0]),
                                     static_cast<float>(transform.uvScale[1])};
                uvTransform.rotation = static_cast<float>(transform.rotation);
                if (transform.texCoordIndex)
                    selectedTexCoord = *transform.texCoordIndex;
            }
            if (selectedTexCoord > 1)
                throw std::runtime_error("glTF texture coordinates above TEXCOORD_1 are not supported yet");
            texCoord = narrowIndex(selectedTexCoord, "texture-coordinate");
            textureIndex = narrowIndex(textureInfo.textureIndex, "texture");
        }

        [[nodiscard]] std::vector<glm::vec3> readVec3Accessor(
            const fastgltf::Asset &asset,
            const size_t accessorIndex,
            const BufferViewData &bufferViews) {
            if (accessorIndex >= asset.accessors.size())
                throw std::runtime_error("glTF attribute refers to an invalid accessor");
            const auto &accessor = asset.accessors[accessorIndex];
            if (accessor.type != fastgltf::AccessorType::Vec3)
                throw std::runtime_error("glTF vec3 attribute has an incompatible accessor type");
            std::vector<glm::vec3> result;
            result.reserve(accessor.count);
            fastgltf::iterateAccessor<glm::vec3>(asset, accessor,
                [&](const glm::vec3 value) { result.push_back(value); }, bufferViews);
            return result;
        }

        [[nodiscard]] std::vector<glm::vec2> readVec2Accessor(
            const fastgltf::Asset &asset,
            const size_t accessorIndex,
            const BufferViewData &bufferViews) {
            if (accessorIndex >= asset.accessors.size())
                throw std::runtime_error("glTF attribute refers to an invalid accessor");
            const auto &accessor = asset.accessors[accessorIndex];
            if (accessor.type != fastgltf::AccessorType::Vec2)
                throw std::runtime_error("glTF vec2 attribute has an incompatible accessor type");
            std::vector<glm::vec2> result;
            result.reserve(accessor.count);
            fastgltf::iterateAccessor<glm::vec2>(asset, accessor,
                [&](const glm::vec2 value) { result.push_back(value); }, bufferViews);
            return result;
        }

        [[nodiscard]] std::vector<glm::vec4> readVec4Accessor(
            const fastgltf::Asset &asset,
            const size_t accessorIndex,
            const BufferViewData &bufferViews) {
            if (accessorIndex >= asset.accessors.size())
                throw std::runtime_error("glTF attribute refers to an invalid accessor");
            const auto &accessor = asset.accessors[accessorIndex];
            if (accessor.type != fastgltf::AccessorType::Vec4)
                throw std::runtime_error("glTF vec4 attribute has an incompatible accessor type");
            std::vector<glm::vec4> result;
            result.reserve(accessor.count);
            fastgltf::iterateAccessor<glm::vec4>(asset, accessor,
                [&](const glm::vec4 value) { result.push_back(value); }, bufferViews);
            return result;
        }

        [[nodiscard]] std::vector<uint32_t> readIndices(
            const fastgltf::Asset &asset,
            const fastgltf::Primitive &primitive,
            const size_t vertexCount,
            const BufferViewData &bufferViews) {
            if (!primitive.indicesAccessor) {
                std::vector<uint32_t> result(vertexCount);
                std::iota(result.begin(), result.end(), 0u);
                return result;
            }
            const size_t accessorIndex = *primitive.indicesAccessor;
            if (accessorIndex >= asset.accessors.size())
                throw std::runtime_error("glTF primitive refers to an invalid index accessor");
            const auto &accessor = asset.accessors[accessorIndex];
            if (accessor.type != fastgltf::AccessorType::Scalar || accessor.normalized ||
                (accessor.componentType != fastgltf::ComponentType::UnsignedByte &&
                 accessor.componentType != fastgltf::ComponentType::UnsignedShort &&
                 accessor.componentType != fastgltf::ComponentType::UnsignedInt))
                throw std::runtime_error("glTF primitive indices must use unsigned scalar values");
            std::vector<uint32_t> result;
            result.reserve(accessor.count);
            fastgltf::iterateAccessor<uint32_t>(asset, accessor,
                [&](const uint32_t value) { result.push_back(value); }, bufferViews);
            for (const uint32_t index : result)
                if (index >= vertexCount)
                    throw std::runtime_error("glTF index is outside the primitive vertex array");
            return result;
        }

        void generateNormals(types::MeshData &meshData,
                             const uint32_t firstVertex,
                             const uint32_t vertexCount,
                             const uint32_t firstIndex,
                             const uint32_t indexCount) {
            std::vector<glm::vec3> normalSums(vertexCount, glm::vec3{0.0f});
            for (uint32_t index = firstIndex; index + 2 < firstIndex + indexCount; index += 3) {
                const uint32_t ia = meshData.indices[index];
                const uint32_t ib = meshData.indices[index + 1];
                const uint32_t ic = meshData.indices[index + 2];
                const glm::vec3 edge1 = meshData.vertices[ib].position - meshData.vertices[ia].position;
                const glm::vec3 edge2 = meshData.vertices[ic].position - meshData.vertices[ia].position;
                const glm::vec3 normal = glm::cross(edge1, edge2);
                if (glm::length(normal) <= 1.0e-8f)
                    continue;
                for (const uint32_t vertexIndex : {ia, ib, ic})
                    normalSums[vertexIndex - firstVertex] += normal;
            }
            for (uint32_t localIndex = 0; localIndex < vertexCount; ++localIndex) {
                auto &normal = meshData.vertices[firstVertex + localIndex].normal;
                normal = glm::length(normalSums[localIndex]) > 1.0e-8f
                    ? glm::normalize(normalSums[localIndex])
                    : glm::vec3{0.0f, 0.0f, 1.0f};
            }
        }

        void generateTangents(types::MeshData &meshData,
                              const uint32_t firstVertex,
                              const uint32_t vertexCount,
                              const uint32_t firstIndex,
                              const uint32_t indexCount,
                              const bool useUv1) {
            std::vector<glm::vec3> tangentSums(vertexCount, glm::vec3{0.0f});
            std::vector<glm::vec3> bitangentSums(vertexCount, glm::vec3{0.0f});
            for (uint32_t index = firstIndex; index + 2 < firstIndex + indexCount; index += 3) {
                const uint32_t ia = meshData.indices[index];
                const uint32_t ib = meshData.indices[index + 1];
                const uint32_t ic = meshData.indices[index + 2];
                const auto &a = meshData.vertices[ia];
                const auto &b = meshData.vertices[ib];
                const auto &c = meshData.vertices[ic];
                const glm::vec3 edge1 = b.position - a.position;
                const glm::vec3 edge2 = c.position - a.position;
                const glm::vec2 uvA = useUv1 ? a.uv1 : a.uv;
                const glm::vec2 uvB = useUv1 ? b.uv1 : b.uv;
                const glm::vec2 uvC = useUv1 ? c.uv1 : c.uv;
                const glm::vec2 uv1 = uvB - uvA;
                const glm::vec2 uv2 = uvC - uvA;
                const float determinant = uv1.x * uv2.y - uv1.y * uv2.x;
                if (std::abs(determinant) < 1.0e-8f)
                    continue;
                const float reciprocal = 1.0f / determinant;
                const glm::vec3 tangent = (edge1 * uv2.y - edge2 * uv1.y) * reciprocal;
                const glm::vec3 bitangent = (edge2 * uv1.x - edge1 * uv2.x) * reciprocal;
                for (const uint32_t vertexIndex : {ia, ib, ic}) {
                    const uint32_t localIndex = vertexIndex - firstVertex;
                    tangentSums[localIndex] += tangent;
                    bitangentSums[localIndex] += bitangent;
                }
            }

            for (uint32_t localIndex = 0; localIndex < vertexCount; ++localIndex) {
                auto &vertex = meshData.vertices[firstVertex + localIndex];
                const glm::vec3 normal = glm::length(vertex.normal) > 1.0e-8f
                    ? glm::normalize(vertex.normal)
                    : glm::vec3{0.0f, 0.0f, 1.0f};
                glm::vec3 tangent = tangentSums[localIndex] -
                    normal * glm::dot(normal, tangentSums[localIndex]);
                if (glm::length(tangent) <= 1.0e-8f)
                    tangent = std::abs(normal.y) < 0.9f
                        ? glm::cross(glm::vec3{0.0f, 1.0f, 0.0f}, normal)
                        : glm::cross(glm::vec3{1.0f, 0.0f, 0.0f}, normal);
                tangent = glm::normalize(tangent);
                const float handedness = glm::dot(glm::cross(normal, tangent),
                    bitangentSums[localIndex]) < 0.0f ? -1.0f : 1.0f;
                vertex.tangent = glm::vec4{tangent, handedness};
            }
        }

        [[nodiscard]] std::vector<uint32_t> triangulate(
            const fastgltf::PrimitiveType type,
            const std::vector<uint32_t> &indices) {
            std::vector<uint32_t> result;
            switch (type) {
                case fastgltf::PrimitiveType::Triangles:
                    if (indices.size() % 3 != 0)
                        throw std::runtime_error("glTF triangle primitive has an incomplete triangle");
                    return indices;
                case fastgltf::PrimitiveType::TriangleStrip:
                    if (indices.size() < 3)
                        return result;
                    result.reserve((indices.size() - 2) * 3);
                    for (size_t index = 0; index + 2 < indices.size(); ++index) {
                        const uint32_t a = indices[index + (index & 1u)];
                        const uint32_t b = indices[index + ((index & 1u) ? 0u : 1u)];
                        const uint32_t c = indices[index + 2];
                        if (a != b && b != c && a != c) {
                            result.push_back(a);
                            result.push_back(b);
                            result.push_back(c);
                        }
                    }
                    return result;
                case fastgltf::PrimitiveType::TriangleFan:
                    if (indices.size() < 3)
                        return result;
                    result.reserve((indices.size() - 2) * 3);
                    for (size_t index = 1; index + 1 < indices.size(); ++index) {
                        result.push_back(indices[0]);
                        result.push_back(indices[index]);
                        result.push_back(indices[index + 1]);
                    }
                    return result;
                case fastgltf::PrimitiveType::Points:
                case fastgltf::PrimitiveType::Lines:
                case fastgltf::PrimitiveType::LineLoop:
                case fastgltf::PrimitiveType::LineStrip:
                    // The renderer's CPU/GPU mesh interface is triangle-only;
                    // retain the rest of the model rather than failing import.
                    return result;
            }
            return result;
        }

        [[nodiscard]] const draco::PointAttribute *findDracoAttribute(
            const draco::Mesh &mesh,
            const fastgltf::DracoCompressedPrimitive &compression,
            const std::string_view semantic) {
            const auto found = compression.findAttribute(semantic);
            if (found == compression.attributes.end())
                return nullptr;
            if (found->accessorIndex > std::numeric_limits<uint32_t>::max())
                throw std::runtime_error("KHR_draco_mesh_compression attribute id is invalid");
            const auto *attribute = mesh.GetAttributeByUniqueId(
                static_cast<uint32_t>(found->accessorIndex));
            if (attribute == nullptr)
                throw std::runtime_error("KHR_draco_mesh_compression attribute id was not found");
            return attribute;
        }

        [[nodiscard]] glm::vec3 decodeDracoVec3(
            const draco::PointAttribute *attribute,
            const draco::PointIndex point,
            const glm::vec3 fallback) {
            if (attribute == nullptr)
                return fallback;
            std::array<float, 3> value{};
            if (!attribute->ConvertValue(attribute->mapped_index(point), value.data()))
                throw std::runtime_error("failed to read KHR_draco_mesh_compression vec3 attribute");
            return {value[0], value[1], value[2]};
        }

        [[nodiscard]] glm::vec2 decodeDracoVec2(
            const draco::PointAttribute *attribute,
            const draco::PointIndex point) {
            if (attribute == nullptr)
                return glm::vec2{0.0f};
            std::array<float, 2> value{};
            if (!attribute->ConvertValue(attribute->mapped_index(point), value.data()))
                throw std::runtime_error("failed to read KHR_draco_mesh_compression vec2 attribute");
            return {value[0], value[1]};
        }

        [[nodiscard]] glm::vec4 decodeDracoVec4(
            const draco::PointAttribute *attribute,
            const draco::PointIndex point) {
            if (attribute == nullptr)
                return {1.0f, 0.0f, 0.0f, 1.0f};
            std::array<float, 4> value{};
            if (!attribute->ConvertValue(attribute->mapped_index(point), value.data()))
                throw std::runtime_error("failed to read KHR_draco_mesh_compression vec4 attribute");
            return {value[0], value[1], value[2], value[3]};
        }

        void appendDracoPrimitive(
            const fastgltf::Asset &asset,
            const fastgltf::Primitive &primitive,
            const BufferViewData &bufferViews,
            const std::optional<uint32_t> materialIndex,
            const bool useUv1ForTangents,
            types::MeshData &meshData) {
            if (!primitive.dracoCompression)
                throw std::logic_error("Draco decoder was called for an uncompressed primitive");
            const auto &compression = *primitive.dracoCompression;
            if (compression.bufferView >= asset.bufferViews.size())
                throw std::runtime_error("KHR_draco_mesh_compression refers to an invalid buffer view");
            const auto compressed = bufferViews(asset, compression.bufferView);
            draco::DecoderBuffer decoderBuffer;
            decoderBuffer.Init(reinterpret_cast<const char *>(compressed.data()), compressed.size());
            draco::Decoder decoder;
            auto decodedResult = decoder.DecodeMeshFromBuffer(&decoderBuffer);
            if (!decodedResult.ok())
                throw std::runtime_error("failed to decode KHR_draco_mesh_compression mesh: " +
                                         decodedResult.status().error_msg_string());
            const draco::Mesh &dracoMesh = *decodedResult.value();

            const auto *position = findDracoAttribute(dracoMesh, compression, "POSITION");
            if (position == nullptr)
                throw std::runtime_error("Draco-compressed glTF primitive has no POSITION attribute");
            const auto *normal = findDracoAttribute(dracoMesh, compression, "NORMAL");
            const auto *uv0 = findDracoAttribute(dracoMesh, compression, "TEXCOORD_0");
            const auto *uv1 = findDracoAttribute(dracoMesh, compression, "TEXCOORD_1");
            const auto *tangent = findDracoAttribute(dracoMesh, compression, "TANGENT");
            // Blender's "Compression" export puts skin influences in the
            // Draco stream too; they must stay parallel to the vertices.
            const auto *joints = findDracoAttribute(dracoMesh, compression, "JOINTS_0");
            const auto *weights = findDracoAttribute(dracoMesh, compression, "WEIGHTS_0");
            const bool skinned = joints != nullptr && weights != nullptr;

            const size_t vertexCount = static_cast<size_t>(dracoMesh.num_faces()) * 3;
            if (vertexCount > kMaxSceneIndex ||
                meshData.vertices.size() > kMaxSceneIndex - vertexCount ||
                meshData.indices.size() > kMaxSceneIndex - vertexCount)
                throw std::length_error("Draco-compressed glTF mesh exceeds renderer limits");
            const uint32_t firstVertex = static_cast<uint32_t>(meshData.vertices.size());
            const uint32_t firstIndex = static_cast<uint32_t>(meshData.indices.size());
            // Earlier static primitives in a skinned mesh get zero weights.
            if (skinned || !meshData.skin.empty())
                meshData.skin.resize(firstVertex);

            for (uint32_t faceIndex = 0; faceIndex < dracoMesh.num_faces(); ++faceIndex) {
                const auto &face = dracoMesh.face(draco::FaceIndex(faceIndex));
                for (const draco::PointIndex point : face) {
                    const glm::vec3 positionValue = decodeDracoVec3(position, point, {});
                    const glm::vec3 normalValue = decodeDracoVec3(normal, point, {0.0f, 0.0f, 1.0f});
                    const glm::vec2 uv0Value = decodeDracoVec2(uv0, point);
                    const glm::vec2 uv1Value = decodeDracoVec2(uv1, point);
                    const glm::vec4 tangentValue = decodeDracoVec4(tangent, point);
                    const uint32_t index = narrowIndex(meshData.vertices.size(), "Draco vertex");
                    meshData.vertices.emplace_back(positionValue, normalValue, uv0Value,
                                                   tangentValue, uv1Value);
                    meshData.indices.push_back(index);
                    if (skinned) {
                        std::array<float, 4> jointValues{};
                        std::array<float, 4> weightValues{};
                        if (!joints->ConvertValue(joints->mapped_index(point), jointValues.data()) ||
                            !weights->ConvertValue(weights->mapped_index(point), weightValues.data()))
                            throw std::runtime_error("failed to read KHR_draco_mesh_compression skin attributes");
                        types::SkinVertex influence;
                        float total = 0.0f;
                        for (int slot = 0; slot < 4; ++slot) {
                            const float joint = std::round(jointValues[slot]);
                            if (!(joint >= 0.0f && joint <= 65535.0f))
                                throw std::runtime_error("KHR_draco_mesh_compression joint index is out of range");
                            influence.joints[slot] = static_cast<uint16_t>(joint);
                            influence.weights[slot] = std::max(weightValues[slot], 0.0f);
                            total += influence.weights[slot];
                        }
                        influence.weights = total > 1.0e-6f ? influence.weights / total : glm::vec4{0.0f};
                        meshData.skin.push_back(influence);
                    } else if (!meshData.skin.empty()) {
                        meshData.skin.emplace_back();
                    }
                }
            }

            if (normal == nullptr)
                generateNormals(meshData, firstVertex, static_cast<uint32_t>(vertexCount),
                                firstIndex, static_cast<uint32_t>(vertexCount));
            if (tangent == nullptr)
                generateTangents(meshData, firstVertex, static_cast<uint32_t>(vertexCount),
                                 firstIndex, static_cast<uint32_t>(vertexCount),
                                 useUv1ForTangents);

            if (vertexCount != 0)
                meshData.primitives.push_back({
                    .firstIndex = firstIndex,
                    .indexCount = static_cast<uint32_t>(vertexCount),
                    .materialIndex = materialIndex,
                });
        }

        // JOINTS_0 / WEIGHTS_0 into MeshData::skin, parallel to the vertices
        // just appended at firstVertex. Unskinned primitives in a skinned mesh
        // get zero weights, which skinning treats as rigid. A fifth or later
        // influence (JOINTS_1) is dropped; Blender exports four by default.
        void appendSkinVertices(
            const fastgltf::Asset &asset,
            const fastgltf::Primitive &primitive,
            const size_t vertexCount,
            const uint32_t firstVertex,
            const BufferViewData &bufferViews,
            types::MeshData &meshData) {
            const auto jointsAttribute = primitive.findAttribute("JOINTS_0");
            const auto weightsAttribute = primitive.findAttribute("WEIGHTS_0");
            const bool skinned = jointsAttribute != primitive.attributes.end() &&
                                 weightsAttribute != primitive.attributes.end();
            if (!skinned && meshData.skin.empty())
                return;
            meshData.skin.resize(firstVertex);
            if (!skinned) {
                meshData.skin.resize(firstVertex + vertexCount);
                return;
            }

            const auto &jointsAccessor = asset.accessors.at(jointsAttribute->accessorIndex);
            const auto &weightsAccessor = asset.accessors.at(weightsAttribute->accessorIndex);
            if (jointsAccessor.type != fastgltf::AccessorType::Vec4 ||
                weightsAccessor.type != fastgltf::AccessorType::Vec4)
                throw std::runtime_error("glTF JOINTS_0 and WEIGHTS_0 must be VEC4");
            if (jointsAccessor.count != vertexCount || weightsAccessor.count != vertexCount)
                throw std::runtime_error("glTF skin attributes have a different vertex count");

            meshData.skin.reserve(firstVertex + vertexCount);
            fastgltf::iterateAccessor<glm::u16vec4>(asset, jointsAccessor,
                [&](const glm::u16vec4 joints) {
                    meshData.skin.push_back({.joints = joints});
                }, bufferViews);
            size_t vertex = firstVertex;
            fastgltf::iterateAccessor<glm::vec4>(asset, weightsAccessor,
                [&](glm::vec4 weights) {
                    weights = glm::max(weights, glm::vec4{0.0f});
                    const float total = weights.x + weights.y + weights.z + weights.w;
                    meshData.skin[vertex++].weights = total > 1.0e-6f ? weights / total : glm::vec4{0.0f};
                }, bufferViews);
        }

        // A mesh's morph target names, by mesh. glTF has no field for them:
        // exporters agree on "targetNames" in the mesh's extras.
        using MorphNames = std::unordered_map<size_t, std::vector<std::string>>;

        void readMorphNames(simdjson::dom::object *extras, const std::size_t objectIndex,
                            const fastgltf::Category objectType, void *userPointer) {
            if (objectType != fastgltf::Category::Meshes || extras == nullptr)
                return;
            simdjson::dom::array names;
            if ((*extras)["targetNames"].get_array().get(names) != simdjson::SUCCESS)
                return;
            std::vector<std::string> &out = (*static_cast<MorphNames *>(userPointer))[objectIndex];
            for (const simdjson::dom::element element : names) {
                std::string_view name;
                out.emplace_back(element.get_string().get(name) == simdjson::SUCCESS ? std::string{name} : std::string{});
            }
        }

        // POSITION offsets of a primitive's morph targets, for the vertices
        // just appended at firstVertex. Primitives of one mesh share targets
        // by index. Normals are worked out from the blended shape instead.
        void appendMorphs(const fastgltf::Asset &asset, const fastgltf::Primitive &primitive,
                          const std::vector<std::string> *names, const size_t vertexCount, const uint32_t firstVertex,
                          const BufferViewData &bufferViews, types::MeshData &meshData) {
            for (size_t target = 0; target < primitive.targets.size(); ++target) {
                if (target >= meshData.morphs.size())
                    meshData.morphs.push_back({
                        .name = names != nullptr && target < names->size() && !(*names)[target].empty()
                            ? (*names)[target] : "morph_" + std::to_string(target)});
                const auto attribute = primitive.findTargetAttribute(target, "POSITION");
                if (attribute == primitive.targets[target].end())
                    continue;
                const auto &accessor = asset.accessors.at(attribute->accessorIndex);
                if (accessor.type != fastgltf::AccessorType::Vec3 || accessor.count != vertexCount)
                    throw std::runtime_error("glTF morph target does not match its primitive's vertices");
                types::MorphTargetData &morph = meshData.morphs[target];
                uint32_t vertex = firstVertex;
                fastgltf::iterateAccessor<glm::vec3>(asset, accessor, [&](const glm::vec3 offset) {
                    if (!std::isfinite(offset.x) || !std::isfinite(offset.y) || !std::isfinite(offset.z))
                        throw std::runtime_error("glTF morph target has an offset that is not finite");
                    if (offset != glm::vec3{0.0f}) {
                        morph.vertices.push_back(vertex);
                        morph.offsets.push_back(offset);
                    }
                    ++vertex;
                }, bufferViews);
            }
        }

        [[nodiscard]] types::MeshData readMesh(
            const fastgltf::Asset &asset,
            const fastgltf::Mesh &sourceMesh,
            const std::vector<std::string> *morphNames,
            const std::vector<types::SceneMaterialData> &materials,
            const BufferViewData &bufferViews) {
            types::MeshData meshData;
            for (const fastgltf::Primitive &primitive : sourceMesh.primitives) {
                std::optional<uint32_t> materialIndex;
                bool useUv1ForTangents = false;
                if (primitive.materialIndex) {
                    const size_t sourceMaterialIndex = *primitive.materialIndex;
                    if (sourceMaterialIndex >= materials.size())
                        throw std::runtime_error("glTF primitive refers to an invalid material");
                    materialIndex = narrowIndex(sourceMaterialIndex, "material");
                    const auto &material = materials[sourceMaterialIndex];
                    useUv1ForTangents = material.normalMapTextureIndex &&
                                        material.normalMapTexCoord == 1;
                }
                if (primitive.dracoCompression) {
                    appendDracoPrimitive(
                        asset, primitive, bufferViews, materialIndex,
                        useUv1ForTangents, meshData);
                    continue;
                }

                const auto positionAttribute = primitive.findAttribute("POSITION");
                if (positionAttribute == primitive.attributes.end())
                    throw std::runtime_error("glTF primitive is missing POSITION");
                const std::vector<glm::vec3> positions = readVec3Accessor(
                    asset, positionAttribute->accessorIndex, bufferViews);
                if (positions.empty())
                    continue;

                const auto normalAttribute = primitive.findAttribute("NORMAL");
                const auto tangentAttribute = primitive.findAttribute("TANGENT");
                const auto indices = readIndices(asset, primitive, positions.size(), bufferViews);
                const auto triangleIndices = triangulate(primitive.type, indices);
                if (triangleIndices.empty())
                    continue;

                const auto uv0Attribute = primitive.findAttribute("TEXCOORD_0");
                const auto uv1Attribute = primitive.findAttribute("TEXCOORD_1");
                const std::vector<glm::vec2> uvs = uv0Attribute == primitive.attributes.end()
                    ? std::vector<glm::vec2>{}
                    : readVec2Accessor(asset, uv0Attribute->accessorIndex, bufferViews);
                const std::vector<glm::vec2> uv1s = uv1Attribute == primitive.attributes.end()
                    ? std::vector<glm::vec2>{}
                    : readVec2Accessor(asset, uv1Attribute->accessorIndex, bufferViews);
                const std::vector<glm::vec3> normals = normalAttribute == primitive.attributes.end()
                    ? std::vector<glm::vec3>{}
                    : readVec3Accessor(asset, normalAttribute->accessorIndex, bufferViews);
                const std::vector<glm::vec4> tangents = tangentAttribute == primitive.attributes.end()
                    ? std::vector<glm::vec4>{}
                    : readVec4Accessor(asset, tangentAttribute->accessorIndex, bufferViews);

                if ((!normals.empty() && normals.size() != positions.size()) ||
                    (!uvs.empty() && uvs.size() != positions.size()) ||
                    (!uv1s.empty() && uv1s.size() != positions.size()) ||
                    (!tangents.empty() && tangents.size() != positions.size()))
                    throw std::runtime_error("glTF primitive attributes have different vertex counts");
                if (positions.size() > kMaxSceneIndex ||
                    meshData.vertices.size() > kMaxSceneIndex - positions.size())
                    throw std::length_error("glTF mesh has too many vertices for the renderer");
                if (triangleIndices.size() > kMaxSceneIndex ||
                    meshData.indices.size() > kMaxSceneIndex - triangleIndices.size())
                    throw std::length_error("glTF mesh has too many indices for the renderer");

                const uint32_t firstVertex = static_cast<uint32_t>(meshData.vertices.size());
                const uint32_t firstIndex = static_cast<uint32_t>(meshData.indices.size());
                for (size_t vertexIndex = 0; vertexIndex < positions.size(); ++vertexIndex) {
                    const glm::vec2 uv0 = uvs.empty() ? glm::vec2{0.0f} : uvs[vertexIndex];
                    const glm::vec2 uv1 = uv1s.empty() ? glm::vec2{0.0f} : uv1s[vertexIndex];
                    const glm::vec3 normal = normals.empty()
                        ? glm::vec3{0.0f, 0.0f, 1.0f}
                        : normals[vertexIndex];
                    const glm::vec4 tangent = tangents.empty()
                        ? glm::vec4{1.0f, 0.0f, 0.0f, 1.0f}
                        : tangents[vertexIndex];
                    meshData.vertices.emplace_back(positions[vertexIndex], normal,
                                                   uv0, tangent, uv1);
                }

                appendSkinVertices(asset, primitive, positions.size(), firstVertex,
                                   bufferViews, meshData);
                appendMorphs(asset, primitive, morphNames, positions.size(), firstVertex, bufferViews, meshData);

                for (const uint32_t index : triangleIndices)
                    meshData.indices.push_back(firstVertex + index);
                if (normals.empty())
                    generateNormals(meshData, firstVertex,
                                    static_cast<uint32_t>(positions.size()), firstIndex,
                                    static_cast<uint32_t>(triangleIndices.size()));
                if (tangents.empty())
                    generateTangents(meshData, firstVertex,
                                     static_cast<uint32_t>(positions.size()), firstIndex,
                                     static_cast<uint32_t>(triangleIndices.size()),
                                     useUv1ForTangents);
                meshData.primitives.push_back({
                    .firstIndex = firstIndex,
                    .indexCount = static_cast<uint32_t>(triangleIndices.size()),
                    .materialIndex = materialIndex,
                });
            }
            // A Draco primitive after a skinned one has no influences of its
            // own; it stays rigid (zero weights) but keeps the arrays parallel.
            if (!meshData.skin.empty())
                meshData.skin.resize(meshData.vertices.size());
            return meshData;
        }

        [[nodiscard]] glm::mat4 toGlm(const fastgltf::math::nmat4x4 &matrix) {
            glm::mat4 result{1.0f};
            for (size_t column = 0; column < 4; ++column)
                for (size_t row = 0; row < 4; ++row)
                    result[column][row] = static_cast<float>(matrix[column][row]);
            return result;
        }

        [[nodiscard]] glm::mat4 localTransform(const fastgltf::Node &node) {
            return toGlm(fastgltf::getLocalTransformMatrix(node));
        }

        [[nodiscard]] types::SceneCameraData readCamera(
            const fastgltf::Camera &sourceCamera,
            const glm::mat4 &worldTransform,
            const float defaultAspectRatio) {
            types::SceneCameraData cameraData;
            cameraData.view = glm::inverse(worldTransform);
            cameraData.name = fallbackName(sourceCamera.name, "glTF camera");

            if (const auto *perspective = std::get_if<fastgltf::Camera::Perspective>(&sourceCamera.camera)) {
                const float aspectRatio = perspective->aspectRatio
                    ? static_cast<float>(*perspective->aspectRatio)
                    : defaultAspectRatio;
                const float zFar = perspective->zfar
                    ? static_cast<float>(*perspective->zfar)
                    : 10000.0f;
                const float yFov = static_cast<float>(perspective->yfov);
                const float zNear = static_cast<float>(perspective->znear);
                if (!std::isfinite(yFov) || !std::isfinite(aspectRatio) ||
                    !std::isfinite(zNear) || !std::isfinite(zFar) ||
                    yFov <= 0.0f || aspectRatio <= 0.0f ||
                    zNear <= 0.0f || zFar <= zNear)
                    throw std::runtime_error("glTF perspective camera has invalid projection parameters");
                cameraData.projection = glm::perspectiveRH_ZO(yFov, aspectRatio, zNear, zFar);
            } else {
                const auto &orthographic = std::get<fastgltf::Camera::Orthographic>(sourceCamera.camera);
                const float xMagnitude = static_cast<float>(orthographic.xmag);
                const float yMagnitude = static_cast<float>(orthographic.ymag);
                const float zNear = static_cast<float>(orthographic.znear);
                const float zFar = static_cast<float>(orthographic.zfar);
                if (!std::isfinite(xMagnitude) || !std::isfinite(yMagnitude) ||
                    !std::isfinite(zNear) || !std::isfinite(zFar) ||
                    xMagnitude <= 0.0f || yMagnitude <= 0.0f ||
                    zNear < 0.0f || zFar <= zNear)
                    throw std::runtime_error("glTF orthographic camera has invalid projection parameters");
                cameraData.projection = glm::orthoRH_ZO(
                    -xMagnitude, xMagnitude, -yMagnitude, yMagnitude, zNear, zFar);
            }
            return cameraData;
        }

        [[nodiscard]] size_t instancingCount(
            const fastgltf::Asset &asset,
            const fastgltf::Node &node) {
            if (node.instancingAttributes.empty())
                return 1;
            const size_t count = asset.accessors.at(node.instancingAttributes.front().accessorIndex).count;
            for (const auto &attribute : node.instancingAttributes)
                if (asset.accessors.at(attribute.accessorIndex).count != count)
                    throw std::runtime_error("EXT_mesh_gpu_instancing attribute counts do not match");
            return count;
        }

        [[nodiscard]] glm::mat4 instanceTransform(
            const fastgltf::Asset &asset,
            const fastgltf::Node &node,
            const size_t instance,
            const BufferViewData &bufferViews) {
            glm::vec3 translation{0.0f};
            glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
            glm::vec3 scale{1.0f};
            for (const auto &attribute : node.instancingAttributes) {
                const auto &accessor = asset.accessors.at(attribute.accessorIndex);
                if (attribute.name == "TRANSLATION") {
                    if (accessor.type != fastgltf::AccessorType::Vec3)
                        throw std::runtime_error("EXT_mesh_gpu_instancing TRANSLATION must be VEC3");
                    translation = fastgltf::getAccessorElement<glm::vec3>(asset, accessor, instance, bufferViews);
                } else if (attribute.name == "SCALE") {
                    if (accessor.type != fastgltf::AccessorType::Vec3)
                        throw std::runtime_error("EXT_mesh_gpu_instancing SCALE must be VEC3");
                    scale = fastgltf::getAccessorElement<glm::vec3>(asset, accessor, instance, bufferViews);
                } else if (attribute.name == "ROTATION") {
                    if (accessor.type != fastgltf::AccessorType::Vec4)
                        throw std::runtime_error("EXT_mesh_gpu_instancing ROTATION must be VEC4");
                    const glm::vec4 xyzw = fastgltf::getAccessorElement<glm::vec4>(asset, accessor, instance, bufferViews);
                    rotation = glm::quat{xyzw.w, xyzw.x, xyzw.y, xyzw.z};
                }
            }
            const glm::mat4 translationMatrix = glm::translate(glm::mat4{1.0f}, translation);
            const glm::mat4 rotationMatrix = glm::mat4_cast(rotation);
            const glm::mat4 scaleMatrix = glm::scale(glm::mat4{1.0f}, scale);
            return translationMatrix * rotationMatrix * scaleMatrix;
        }

        struct NodeRest {
            glm::vec3 translation{0.0f};
            glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
            glm::vec3 scale{1.0f};
        };

        [[nodiscard]] NodeRest nodeRest(const fastgltf::Node &node) {
            const auto toVec3 = [](const fastgltf::math::nvec3 &value) {
                return glm::vec3{static_cast<float>(value[0]), static_cast<float>(value[1]),
                                 static_cast<float>(value[2])};
            };
            const auto toQuat = [](const fastgltf::math::nquat &value) {
                return glm::normalize(glm::quat{static_cast<float>(value.w()), static_cast<float>(value.x()),
                                                static_cast<float>(value.y()), static_cast<float>(value.z())});
            };
            NodeRest rest;
            std::visit(Overloaded{
                [&](const fastgltf::TRS &trs) {
                    rest = {toVec3(trs.translation), toQuat(trs.rotation), toVec3(trs.scale)};
                },
                [&](const fastgltf::math::nmat4x4 &matrix) {
                    fastgltf::math::nvec3 scale;
                    fastgltf::math::nquat rotation;
                    fastgltf::math::nvec3 translation;
                    fastgltf::math::decomposeTransformMatrix(matrix, scale, rotation, translation);
                    rest = {toVec3(translation), toQuat(rotation), toVec3(scale)};
                },
            }, node.transform);
            return rest;
        }

        [[nodiscard]] std::string nodeName(const fastgltf::Asset &asset, const size_t nodeIndex) {
            return fallbackName(asset.nodes.at(nodeIndex).name, "node_" + std::to_string(nodeIndex));
        }

        // Global transform and parent of every node, scene or not. Skins and
        // animations reach nodes the visited scene never draws (bones).
        struct NodeHierarchy {
            std::vector<std::optional<size_t>> parent;
            std::vector<glm::mat4> global;
        };

        [[nodiscard]] NodeHierarchy nodeHierarchy(const fastgltf::Asset &asset) {
            const size_t count = asset.nodes.size();
            NodeHierarchy hierarchy{
                .parent = std::vector<std::optional<size_t>>(count),
                .global = std::vector<glm::mat4>(count, glm::mat4{1.0f}),
            };
            for (size_t index = 0; index < count; ++index)
                for (const size_t child : asset.nodes[index].children) {
                    if (child >= count)
                        throw std::runtime_error("glTF node hierarchy contains an invalid node reference");
                    if (hierarchy.parent[child])
                        throw std::runtime_error("glTF node has more than one parent");
                    hierarchy.parent[child] = index;
                }
            std::vector<uint8_t> state(count, 0); // 0 unvisited, 1 in progress, 2 done
            const auto resolve = [&](const auto &self, const size_t index) -> void {
                if (state[index] == 2)
                    return;
                if (state[index] == 1)
                    throw std::runtime_error("glTF node hierarchy contains a cycle");
                state[index] = 1;
                const glm::mat4 local = toGlm(fastgltf::getLocalTransformMatrix(asset.nodes[index]));
                if (const auto parent = hierarchy.parent[index]) {
                    self(self, *parent);
                    hierarchy.global[index] = hierarchy.global[*parent] * local;
                } else {
                    hierarchy.global[index] = local;
                }
                state[index] = 2;
            };
            for (size_t index = 0; index < count; ++index)
                resolve(resolve, index);
            return hierarchy;
        }

        [[nodiscard]] types::SkinData readSkin(
            const fastgltf::Asset &asset,
            const fastgltf::Skin &sourceSkin,
            const size_t skinIndex,
            const NodeHierarchy &hierarchy,
            const BufferViewData &bufferViews) {
            if (sourceSkin.joints.empty())
                throw std::runtime_error("glTF skin has no joints");
            if (sourceSkin.joints.size() > std::numeric_limits<uint16_t>::max())
                throw std::length_error("glTF skin has too many joints");

            types::SkinData skin;
            skin.name = fallbackName(sourceSkin.name, "skin_" + std::to_string(skinIndex));
            std::vector<glm::mat4> inverseBinds(sourceSkin.joints.size(), glm::mat4{1.0f});
            if (sourceSkin.inverseBindMatrices) {
                const auto &accessor = asset.accessors.at(*sourceSkin.inverseBindMatrices);
                if (accessor.type != fastgltf::AccessorType::Mat4)
                    throw std::runtime_error("glTF inverseBindMatrices must be MAT4");
                if (accessor.count < sourceSkin.joints.size())
                    throw std::runtime_error("glTF skin has fewer inverse bind matrices than joints");
                size_t index = 0;
                fastgltf::iterateAccessor<glm::mat4>(asset, accessor, [&](const glm::mat4 &matrix) {
                    if (index < inverseBinds.size())
                        inverseBinds[index] = matrix;
                    ++index;
                }, bufferViews);
            }

            std::unordered_map<size_t, uint32_t> jointOfNode;
            for (size_t index = 0; index < sourceSkin.joints.size(); ++index) {
                const size_t node = sourceSkin.joints[index];
                if (node >= asset.nodes.size())
                    throw std::runtime_error("glTF skin refers to an invalid joint node");
                if (!jointOfNode.emplace(node, static_cast<uint32_t>(index)).second)
                    throw std::runtime_error("glTF skin lists a joint twice");
            }

            // Roots must share one parent outside the skin: one skeleton, one
            // space. The usual Blender export (one Armature) always does.
            std::optional<std::optional<size_t>> rootParent;
            skin.joints.reserve(sourceSkin.joints.size());
            for (size_t index = 0; index < sourceSkin.joints.size(); ++index) {
                const size_t node = sourceSkin.joints[index];
                const NodeRest rest = nodeRest(asset.nodes[node]);
                types::JointData joint{
                    .name = nodeName(asset, node),
                    .translation = rest.translation,
                    .rotation = rest.rotation,
                    .scale = rest.scale,
                    .inverseBind = inverseBinds[index],
                };
                const auto parentNode = hierarchy.parent[node];
                if (parentNode) {
                    if (const auto found = jointOfNode.find(*parentNode); found != jointOfNode.end())
                        joint.parent = found->second;
                }
                if (!joint.parent) {
                    if (rootParent && *rootParent != parentNode)
                        throw std::runtime_error("glTF skin '" + skin.name +
                                                 "' has root joints under different parents");
                    rootParent = parentNode;
                }
                skin.joints.push_back(std::move(joint));
            }
            if (rootParent && *rootParent)
                skin.skeletonRoot = hierarchy.global[**rootParent];
            return skin;
        }

        [[nodiscard]] std::vector<float> readScalarAccessor(
            const fastgltf::Asset &asset,
            const size_t accessorIndex,
            const BufferViewData &bufferViews) {
            const auto &accessor = asset.accessors.at(accessorIndex);
            if (accessor.type != fastgltf::AccessorType::Scalar)
                throw std::runtime_error("glTF animation input must be SCALAR");
            std::vector<float> result;
            result.reserve(accessor.count);
            fastgltf::iterateAccessor<float>(asset, accessor,
                [&](const float value) { result.push_back(value); }, bufferViews);
            return result;
        }

        [[nodiscard]] glm::quat rotationOf(const glm::mat4 &matrix) {
            const glm::mat3 basis{glm::normalize(glm::vec3{matrix[0]}),
                                  glm::normalize(glm::vec3{matrix[1]}),
                                  glm::normalize(glm::vec3{matrix[2]})};
            return glm::normalize(glm::quat_cast(basis));
        }

        [[nodiscard]] types::AnimationClipData readAnimation(
            const fastgltf::Asset &asset,
            const fastgltf::Animation &sourceAnimation,
            const size_t animationIndex,
            const NodeHierarchy &hierarchy,
            const BufferViewData &bufferViews) {
            types::AnimationClipData clip;
            clip.name = fallbackName(sourceAnimation.name, "animation_" + std::to_string(animationIndex));
            std::unordered_map<size_t, bool> restRecorded;
            for (const fastgltf::AnimationChannel &channel : sourceAnimation.channels) {
                // Morph weights are not supported; a channel without a node
                // targets something the base spec cannot name.
                if (!channel.nodeIndex || channel.path == fastgltf::AnimationPath::Weights)
                    continue;
                if (*channel.nodeIndex >= asset.nodes.size())
                    throw std::runtime_error("glTF animation channel targets an invalid node");
                if (channel.samplerIndex >= sourceAnimation.samplers.size())
                    throw std::runtime_error("glTF animation channel refers to an invalid sampler");
                const fastgltf::AnimationSampler &sampler = sourceAnimation.samplers[channel.samplerIndex];

                types::AnimationChannelData data;
                data.target = nodeName(asset, *channel.nodeIndex);
                data.interpolation = sampler.interpolation == fastgltf::AnimationInterpolation::Step
                    ? types::AnimationInterpolation::Step
                    : sampler.interpolation == fastgltf::AnimationInterpolation::CubicSpline
                    ? types::AnimationInterpolation::CubicSpline
                    : types::AnimationInterpolation::Linear;
                data.times = readScalarAccessor(asset, sampler.inputAccessor, bufferViews);

                const auto &output = asset.accessors.at(sampler.outputAccessor);
                if (channel.path == fastgltf::AnimationPath::Rotation) {
                    data.property = types::AnimationProperty::Rotation;
                    if (output.type != fastgltf::AccessorType::Vec4)
                        throw std::runtime_error("glTF rotation output must be VEC4");
                    data.values.reserve(output.count);
                    fastgltf::iterateAccessor<glm::vec4>(asset, output,
                        [&](const glm::vec4 value) { data.values.push_back(value); }, bufferViews);
                } else {
                    data.property = channel.path == fastgltf::AnimationPath::Translation
                        ? types::AnimationProperty::Translation
                        : types::AnimationProperty::Scale;
                    if (output.type != fastgltf::AccessorType::Vec3)
                        throw std::runtime_error("glTF translation and scale output must be VEC3");
                    data.values.reserve(output.count);
                    fastgltf::iterateAccessor<glm::vec3>(asset, output,
                        [&](const glm::vec3 value) { data.values.emplace_back(value, 0.0f); }, bufferViews);
                }

                const size_t perKey = data.interpolation == types::AnimationInterpolation::CubicSpline ? 3 : 1;
                if (data.times.empty() || data.values.size() != data.times.size() * perKey)
                    throw std::runtime_error("glTF animation '" + clip.name +
                                             "' has a sampler whose input and output counts disagree");
                for (size_t key = 0; key < data.times.size(); ++key) {
                    if (!std::isfinite(data.times[key]) || (key > 0 && data.times[key] < data.times[key - 1]))
                        throw std::runtime_error("glTF animation '" + clip.name +
                                                 "' has keyframe times out of order");
                }
                clip.duration = std::max(clip.duration, data.times.back());

                if (!restRecorded[*channel.nodeIndex]) {
                    restRecorded[*channel.nodeIndex] = true;
                    const NodeRest rest = nodeRest(asset.nodes[*channel.nodeIndex]);
                    const auto parent = hierarchy.parent[*channel.nodeIndex];
                    clip.rest.push_back({
                        .target = data.target,
                        .translation = rest.translation,
                        .rotation = rest.rotation,
                        .scale = rest.scale,
                        .parentRotation = parent ? rotationOf(hierarchy.global[*parent])
                                                 : glm::quat{1.0f, 0.0f, 0.0f, 0.0f},
                    });
                }
                clip.channels.push_back(std::move(data));
            }
            return clip;
        }
    }

    static types::VisualAssetBundle importDocument(fastgltf::GltfDataGetter &file,
                                                  const std::filesystem::path &directory,
                                                  const std::string_view name, const float aspectRatio,
                                                  const fastgltf::Options options,
                                                  const ImageStorage images) {
        // Enable every extension implemented by fastgltf. The importer consumes
        // geometry, materials, skins and node TRS animation.
        constexpr auto allKnownExtensions = static_cast<fastgltf::Extensions>(
            std::numeric_limits<std::underlying_type_t<fastgltf::Extensions>>::max());
        fastgltf::Parser parser{allKnownExtensions};
        MorphNames morphNames;
        parser.setUserPointer(&morphNames);
        parser.setExtrasParseCallback(readMorphNames);
        auto parseResult = parser.loadGltf(file, directory, options);
        if (parseResult.has_error())
            throw std::runtime_error("failed to parse glTF '" + std::string{name} + "': " +
                                     std::string{fastgltf::getErrorMessage(parseResult.error())});
        fastgltf::Asset document = std::move(parseResult.get());
        const BufferViewData bufferViews{document};

        types::VisualAssetBundle sceneData;
        const fastgltf::Scene *sourceScene = nullptr;
        if (document.defaultScene && *document.defaultScene < document.scenes.size())
            sourceScene = &document.scenes[*document.defaultScene];
        else if (!document.scenes.empty())
            sourceScene = &document.scenes.front();
        sceneData.name = sourceScene != nullptr
            ? fallbackName(sourceScene->name, std::string{name})
            : std::string{name};

        // Decode the image source chosen for each texture. This allows an
        // unsupported optional alternate (for example a KTX2 BasisU image)
        // to coexist with a core PNG/JPEG fallback.
        std::vector<std::optional<size_t>> textureSourceImages;
        std::vector<bool> usedImages(document.images.size(), false);
        textureSourceImages.reserve(document.textures.size());
        for (const auto &texture : document.textures) {
            const auto imageIndex = texture.imageIndex
                ? texture.imageIndex
                : texture.basisuImageIndex
                ? texture.basisuImageIndex
                : texture.webpImageIndex
                ? texture.webpImageIndex
                : texture.avifImageIndex
                ? texture.avifImageIndex
                : texture.ddsImageIndex;
            if (imageIndex) {
                if (*imageIndex >= document.images.size())
                    throw std::runtime_error("glTF texture refers to an invalid image");
                usedImages[*imageIndex] = true;
            }
            textureSourceImages.push_back(imageIndex ? std::optional<size_t>{*imageIndex} : std::nullopt);
        }

        std::vector<std::optional<uint32_t>> imageIndices(document.images.size());
        sceneData.images.reserve(document.textures.size());
        for (size_t index = 0; index < document.images.size(); ++index) {
            if (!usedImages[index])
                continue;
            const auto &image = document.images[index];
            const auto encoded = imageBytes(document, image, bufferViews);
            std::vector<uint8_t> bytes(encoded.size());
            std::transform(encoded.begin(), encoded.end(), bytes.begin(), [](const std::byte value) {
                return std::to_integer<uint8_t>(value);
            });
            imageIndices[index] = narrowIndex(sceneData.images.size(), "image");
            if (bytes.empty())
                throw std::runtime_error("imported image is empty");
            sceneData.images.push_back({
                .name = fallbackName(image.name, "image_" + std::to_string(index)),
                .mimeType = mimeTypeName(imageMimeType(image)),
                .encoded = std::move(bytes),
            });
        }
        decodeImages(sceneData.images, images);

        sceneData.samplers.reserve(document.samplers.size());
        for (const auto &sampler : document.samplers) {
            sceneData.samplers.push_back({
                .magFilter = sampler.magFilter
                    ? readFilter(*sampler.magFilter, types::TextureFilter::Linear)
                    : types::TextureFilter::Linear,
                .minFilter = sampler.minFilter
                    ? readFilter(*sampler.minFilter, types::TextureFilter::LinearMipmapLinear)
                    : types::TextureFilter::LinearMipmapLinear,
                .wrapS = readWrap(sampler.wrapS),
                .wrapT = readWrap(sampler.wrapT),
            });
        }

        sceneData.textures.reserve(document.textures.size());
        for (size_t textureIndex = 0; textureIndex < document.textures.size(); ++textureIndex) {
            const auto &texture = document.textures[textureIndex];
            if (!textureSourceImages[textureIndex])
                throw std::runtime_error("glTF texture has no image source");
            sceneData.textures.push_back({
                .imageIndex = *imageIndices[*textureSourceImages[textureIndex]],
                .samplerIndex = texture.samplerIndex
                    ? std::optional<uint32_t>{narrowIndex(*texture.samplerIndex, "sampler")}
                    : std::nullopt,
            });
        }

        sceneData.materials.reserve(document.materials.size());
        for (size_t index = 0; index < document.materials.size(); ++index) {
            const auto &sourceMaterial = document.materials[index];
            types::SceneMaterialData materialData{
                .name = fallbackName(sourceMaterial.name, "material_" + std::to_string(index)),
                .baseColorFactor = toGlm(sourceMaterial.pbrData.baseColorFactor),
                .metallicFactor = static_cast<float>(sourceMaterial.pbrData.metallicFactor),
                .roughnessFactor = static_cast<float>(sourceMaterial.pbrData.roughnessFactor),
                .emissiveFactor = toGlm(sourceMaterial.emissiveFactor),
                .alphaMode = sourceMaterial.alphaMode == fastgltf::AlphaMode::Opaque
                    ? types::MaterialAlphaMode::Opaque
                    : sourceMaterial.alphaMode == fastgltf::AlphaMode::Mask
                    ? types::MaterialAlphaMode::Mask
                    : types::MaterialAlphaMode::Blend,
                .alphaCutoff = static_cast<float>(sourceMaterial.alphaCutoff),
                .unlit = sourceMaterial.unlit,
                .doubleSided = sourceMaterial.doubleSided,
            };
            if (sourceMaterial.pbrData.baseColorTexture) {
                readTextureInfo(*sourceMaterial.pbrData.baseColorTexture,
                                materialData.baseColorTextureIndex,
                                materialData.baseColorTexCoord,
                                materialData.baseColorTransform);
            } else if (sourceMaterial.specularGlossiness &&
                       sourceMaterial.specularGlossiness->diffuseTexture) {
                materialData.baseColorFactor = toGlm(sourceMaterial.specularGlossiness->diffuseFactor);
                readTextureInfo(*sourceMaterial.specularGlossiness->diffuseTexture,
                                materialData.baseColorTextureIndex,
                                materialData.baseColorTexCoord,
                                materialData.baseColorTransform);
            }
            if (sourceMaterial.pbrData.metallicRoughnessTexture)
                readTextureInfo(*sourceMaterial.pbrData.metallicRoughnessTexture,
                                materialData.metallicRoughnessTextureIndex,
                                materialData.metallicRoughnessTexCoord,
                                materialData.metallicRoughnessTransform);
            if (sourceMaterial.normalTexture) {
                readTextureInfo(*sourceMaterial.normalTexture,
                                materialData.normalMapTextureIndex,
                                materialData.normalMapTexCoord,
                                materialData.normalMapTransform);
                materialData.normalScale = static_cast<float>(sourceMaterial.normalTexture->scale);
            }
            if (sourceMaterial.occlusionTexture) {
                readTextureInfo(*sourceMaterial.occlusionTexture,
                                materialData.occlusionTextureIndex,
                                materialData.occlusionTexCoord,
                                materialData.occlusionTransform);
                materialData.occlusionStrength = static_cast<float>(sourceMaterial.occlusionTexture->strength);
            }
            if (sourceMaterial.emissiveTexture)
                readTextureInfo(*sourceMaterial.emissiveTexture,
                                materialData.emissiveTextureIndex,
                                materialData.emissiveTexCoord,
                                materialData.emissiveTransform);
            sceneData.materials.push_back(std::move(materialData));
        }

        std::vector<std::optional<uint32_t>> meshIndices(document.meshes.size());
        const auto ensureMesh = [&](const size_t sourceIndex) -> uint32_t {
            if (sourceIndex >= document.meshes.size())
                throw std::runtime_error("glTF node refers to an invalid mesh");
            if (!meshIndices[sourceIndex]) {
                if (sceneData.meshes.size() >= kMaxSceneIndex)
                    throw std::length_error("glTF scene contains too many meshes");
                meshIndices[sourceIndex] = static_cast<uint32_t>(sceneData.meshes.size());
                sceneData.meshes.push_back(readMesh(
                    document, document.meshes[sourceIndex],
                    morphNames.contains(sourceIndex) ? &morphNames.at(sourceIndex) : nullptr,
                    sceneData.materials, bufferViews));
            }
            return *meshIndices[sourceIndex];
        };

        // Skins come first so mesh nodes can refer to them while visited.
        // Skins and clips are kept in document order: the engine addresses
        // clips by name or by that index.
        if (!document.skins.empty() || !document.animations.empty()) {
            const NodeHierarchy hierarchy = nodeHierarchy(document);
            sceneData.skins.reserve(document.skins.size());
            for (size_t index = 0; index < document.skins.size(); ++index)
                sceneData.skins.push_back(readSkin(document, document.skins[index], index, hierarchy, bufferViews));
            sceneData.animations.reserve(document.animations.size());
            for (size_t index = 0; index < document.animations.size(); ++index)
                sceneData.animations.push_back(readAnimation(document, document.animations[index], index,
                                                             hierarchy, bufferViews));
        }

        std::vector<bool> hasParent(document.nodes.size(), false);
        for (const auto &node : document.nodes)
            for (const size_t child : node.children)
                if (child < hasParent.size())
                    hasParent[child] = true;

        const auto visitNode = [&](const auto &self,
                                   const size_t nodeIndex,
                                   const glm::mat4 &parentTransform) -> void {
            if (nodeIndex >= document.nodes.size())
                throw std::runtime_error("glTF node hierarchy contains an invalid node reference");
            const auto &node = document.nodes[nodeIndex];
            const glm::mat4 worldTransform = parentTransform * localTransform(node);

            if (node.meshIndex) {
                const uint32_t meshIndex = ensureMesh(*node.meshIndex);
                const size_t count = instancingCount(document, node);
                for (size_t instance = 0; instance < count; ++instance) {
                    if (sceneData.objects.size() >= kMaxSceneIndex)
                        throw std::length_error("glTF scene contains too many objects");
                    const glm::mat4 instanceMatrix = node.instancingAttributes.empty()
                        ? glm::mat4{1.0f}
                        : instanceTransform(document, node, instance, bufferViews);
                    const std::string nodeName = fallbackName(
                        node.name, "node_" + std::to_string(nodeIndex));
                    std::optional<uint32_t> skinIndex;
                    if (node.skinIndex) {
                        if (*node.skinIndex >= sceneData.skins.size())
                            throw std::runtime_error("glTF node refers to an invalid skin");
                        skinIndex = narrowIndex(*node.skinIndex, "skin");
                    }
                    sceneData.objects.push_back({
                        .meshIndex = meshIndex,
                        .worldTransform = worldTransform * instanceMatrix,
                        .name = count > 1 ? nodeName + "_" + std::to_string(instance) : nodeName,
                        .skinIndex = skinIndex,
                    });
                }
            }

            if (node.cameraIndex) {
                if (*node.cameraIndex >= document.cameras.size())
                    throw std::runtime_error("glTF node refers to an invalid camera");
                if (!sceneData.activeCameraIndex)
                    sceneData.activeCameraIndex = narrowIndex(sceneData.cameras.size(), "camera");
                sceneData.cameras.push_back(readCamera(
                    document.cameras[*node.cameraIndex], worldTransform, aspectRatio));
            }

            // Morph weights are not imported; their base geometry still is.
            for (const size_t child : node.children)
                self(self, child, worldTransform);
        };

        if (sourceScene != nullptr) {
            for (const size_t root : sourceScene->nodeIndices)
                visitNode(visitNode, root, glm::mat4{1.0f});
        } else {
            for (size_t nodeIndex = 0; nodeIndex < document.nodes.size(); ++nodeIndex)
                if (!hasParent[nodeIndex])
                    visitNode(visitNode, nodeIndex, glm::mat4{1.0f});
        }

        if (!sceneData.activeCameraIndex)
            addDefaultCamera(sceneData, aspectRatio);
        return sceneData;
    }
    types::VisualAssetBundle GltfImporter::load(const std::filesystem::path &path,
                                        const float aspectRatio,
                                        const ImageStorage images) const {
        if (!std::isfinite(aspectRatio) || aspectRatio <= 0.0f)
            throw std::invalid_argument("glTF import aspect ratio must be finite and positive");

        fastgltf::GltfFileStream file{path};
        if (!file.isOpen())
            throw std::runtime_error("failed to open glTF file '" + path.string() + "'");

        return importDocument(file, path.has_parent_path() ? path.parent_path() : std::filesystem::path{"."},
                              path.stem().string(), aspectRatio,
                              fastgltf::Options::LoadExternalBuffers | fastgltf::Options::LoadExternalImages, images);
    }

    types::VisualAssetBundle GltfImporter::loadGlb(const std::span<const std::byte> bytes,
                                                   const std::string_view name) const {
        auto file = fastgltf::GltfDataBuffer::FromBytes(bytes.data(), bytes.size());
        if (file.has_error())
            throw std::runtime_error("failed to read embedded GLB '" + std::string{name} + "'");
        return importDocument(file.get(), ".", name, 4.0f / 3.0f, fastgltf::Options::None, ImageStorage::Pixels);
    }

}
