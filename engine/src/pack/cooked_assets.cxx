#include "engine/pack/cooked_assets.hxx"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "assets/image_decode.hxx"

namespace york::engine::pack {
    namespace {
        // Little-endian binary writer/reader for the cooked bundle. Plain
        // fields are copied as raw bytes; vectors and optionals carry a count
        // or presence flag. The format is private to one engine version, but not
        // to one machine: a game cooked here runs on every platform, all of them
        // 64-bit and little-endian, so only fixed-size types go in.
        struct Writer {
            std::string out;

            template <typename T>
            void pod(const T &value) {
                static_assert(std::is_trivially_copyable_v<T>);
                const auto *bytes = reinterpret_cast<const char *>(&value);
                out.append(bytes, sizeof(T));
            }
            void u32(const std::uint32_t value) { pod(value); }
            void text(const std::string &value) {
                u32(static_cast<std::uint32_t>(value.size()));
                out += value;
            }
            template <typename T>
            void vec(const std::vector<T> &values) {
                static_assert(std::is_trivially_copyable_v<T>);
                u32(static_cast<std::uint32_t>(values.size()));
                if (!values.empty())
                    out.append(reinterpret_cast<const char *>(values.data()), values.size() * sizeof(T));
            }
            template <typename T>
            void opt(const std::optional<T> &value) {
                pod<std::uint8_t>(value.has_value() ? 1 : 0);
                if (value)
                    pod(*value);
            }
        };

        struct Reader {
            std::string_view data;
            std::size_t at{};

            void need(const std::size_t count) const {
                if (at + count > data.size())
                    throw std::runtime_error("cooked asset is truncated");
            }
            template <typename T>
            T pod() {
                static_assert(std::is_trivially_copyable_v<T>);
                need(sizeof(T));
                T value;
                std::memcpy(&value, data.data() + at, sizeof(T));
                at += sizeof(T);
                return value;
            }
            std::uint32_t u32() { return pod<std::uint32_t>(); }
            std::string text() {
                const std::uint32_t size = u32();
                need(size);
                std::string value{data.substr(at, size)};
                at += size;
                return value;
            }
            template <typename T>
            std::vector<T> vec() {
                static_assert(std::is_trivially_copyable_v<T>);
                const std::size_t count = u32();
                need(count * sizeof(T));
                std::vector<T> values(count);
                if (count > 0)
                    std::memcpy(static_cast<void *>(values.data()), data.data() + at, count * sizeof(T));
                at += count * sizeof(T);
                return values;
            }
            template <typename T>
            std::optional<T> opt() {
                return pod<std::uint8_t>() ? std::optional<T>{pod<T>()} : std::nullopt;
            }
        };

        // Runtime paint is per instance; keep the original 56-byte cooked
        // vertex layout so existing packed models remain readable.
        struct CookedVertex {
            glm::f32vec3 position;
            glm::f32vec3 normal;
            glm::f32vec2 uv;
            glm::f32vec2 uv1;
            glm::f32vec4 tangent;
        };
        static_assert(sizeof(CookedVertex) == 56);

        void writeMaterial(Writer &writer, const types::SceneMaterialData &material) {
            writer.text(material.name);
            // Everything after the name is trivially copyable up to alpha mode.
            writer.pod(material.baseColorFactor);
            writer.opt(material.baseColorTextureIndex);
            writer.pod(material.baseColorTexCoord);
            writer.pod(material.baseColorTransform);
            writer.pod(material.metallicFactor);
            writer.pod(material.roughnessFactor);
            writer.opt(material.metallicRoughnessTextureIndex);
            writer.pod(material.metallicRoughnessTexCoord);
            writer.pod(material.metallicRoughnessTransform);
            writer.opt(material.normalMapTextureIndex);
            writer.pod(material.normalMapTexCoord);
            writer.pod(material.normalMapTransform);
            writer.pod(material.normalScale);
            writer.opt(material.occlusionTextureIndex);
            writer.pod(material.occlusionTexCoord);
            writer.pod(material.occlusionTransform);
            writer.pod(material.occlusionStrength);
            writer.pod(material.emissiveFactor);
            writer.opt(material.emissiveTextureIndex);
            writer.pod(material.emissiveTexCoord);
            writer.pod(material.emissiveTransform);
            writer.opt(material.shininessMapTextureIndex);
            writer.opt(material.reflectionMapTextureIndex);
            writer.pod(material.alphaMode);
            writer.pod(material.alphaCutoff);
            writer.pod<std::uint8_t>(material.unlit ? 1 : 0);
            writer.pod<std::uint8_t>(material.doubleSided ? 1 : 0);
        }

        types::SceneMaterialData readMaterial(Reader &reader) {
            types::SceneMaterialData material;
            material.name = reader.text();
            material.baseColorFactor = reader.pod<glm::vec4>();
            material.baseColorTextureIndex = reader.opt<std::uint32_t>();
            material.baseColorTexCoord = reader.pod<std::uint32_t>();
            material.baseColorTransform = reader.pod<types::TextureUvTransform>();
            material.metallicFactor = reader.pod<float>();
            material.roughnessFactor = reader.pod<float>();
            material.metallicRoughnessTextureIndex = reader.opt<std::uint32_t>();
            material.metallicRoughnessTexCoord = reader.pod<std::uint32_t>();
            material.metallicRoughnessTransform = reader.pod<types::TextureUvTransform>();
            material.normalMapTextureIndex = reader.opt<std::uint32_t>();
            material.normalMapTexCoord = reader.pod<std::uint32_t>();
            material.normalMapTransform = reader.pod<types::TextureUvTransform>();
            material.normalScale = reader.pod<float>();
            material.occlusionTextureIndex = reader.opt<std::uint32_t>();
            material.occlusionTexCoord = reader.pod<std::uint32_t>();
            material.occlusionTransform = reader.pod<types::TextureUvTransform>();
            material.occlusionStrength = reader.pod<float>();
            material.emissiveFactor = reader.pod<glm::vec3>();
            material.emissiveTextureIndex = reader.opt<std::uint32_t>();
            material.emissiveTexCoord = reader.pod<std::uint32_t>();
            material.emissiveTransform = reader.pod<types::TextureUvTransform>();
            material.shininessMapTextureIndex = reader.opt<std::uint32_t>();
            material.reflectionMapTextureIndex = reader.opt<std::uint32_t>();
            material.alphaMode = reader.pod<types::MaterialAlphaMode>();
            material.alphaCutoff = reader.pod<float>();
            material.unlit = reader.pod<std::uint8_t>() != 0;
            material.doubleSided = reader.pod<std::uint8_t>() != 0;
            return material;
        }
    }

    std::string cookBundle(const types::VisualAssetBundle &bundle) {
        Writer writer;
        writer.text(bundle.name);

        writer.u32(static_cast<std::uint32_t>(bundle.images.size()));
        for (const types::ImageData &image : bundle.images) {
            writer.text(image.name);
            writer.text(image.mimeType);
            writer.u32(image.width);
            writer.u32(image.height);
            // The image file when there is one, else its pixels.
            writer.pod<std::uint8_t>(image.encoded.empty() ? 0 : 1);
            writer.vec(image.encoded.empty() ? image.rgbaPixels : image.encoded);
        }

        writer.vec(bundle.samplers);
        writer.vec(bundle.textures);

        writer.u32(static_cast<std::uint32_t>(bundle.materials.size()));
        for (const types::SceneMaterialData &material : bundle.materials)
            writeMaterial(writer, material);

        writer.u32(static_cast<std::uint32_t>(bundle.meshes.size()));
        for (const types::MeshData &mesh : bundle.meshes) {
            writer.u32(static_cast<std::uint32_t>(mesh.vertices.size()));
            for (const auto &vertex : mesh.vertices)
                writer.pod(CookedVertex{vertex.position, vertex.normal, vertex.uv, vertex.uv1, vertex.tangent});
            writer.vec(mesh.indices);
            writer.u32(static_cast<std::uint32_t>(mesh.primitives.size()));
            for (const types::MeshPrimitiveData &primitive : mesh.primitives) {
                writer.u32(primitive.firstIndex);
                writer.u32(primitive.indexCount);
                writer.opt(primitive.materialIndex);
            }
        }

        writer.u32(static_cast<std::uint32_t>(bundle.objects.size()));
        for (const types::SceneObjectData &object : bundle.objects) {
            writer.u32(object.meshIndex);
            writer.pod(object.worldTransform);
            writer.text(object.name);
        }

        writer.u32(static_cast<std::uint32_t>(bundle.cameras.size()));
        for (const types::SceneCameraData &camera : bundle.cameras) {
            writer.pod(camera.view);
            writer.pod(camera.projection);
            writer.text(camera.name);
        }
        writer.opt(bundle.activeCameraIndex);

        // Rigging and animation, appended so the static part keeps its layout.
        for (const types::MeshData &mesh : bundle.meshes)
            writer.vec(mesh.skin);
        for (const types::SceneObjectData &object : bundle.objects)
            writer.opt(object.skinIndex);

        writer.u32(static_cast<std::uint32_t>(bundle.skins.size()));
        for (const types::SkinData &skin : bundle.skins) {
            writer.text(skin.name);
            writer.pod(skin.skeletonRoot);
            writer.u32(static_cast<std::uint32_t>(skin.joints.size()));
            for (const types::JointData &joint : skin.joints) {
                writer.text(joint.name);
                writer.opt(joint.parent);
                writer.pod(joint.translation);
                writer.pod(joint.rotation);
                writer.pod(joint.scale);
                writer.pod(joint.inverseBind);
            }
        }

        writer.u32(static_cast<std::uint32_t>(bundle.animations.size()));
        for (const types::AnimationClipData &clip : bundle.animations) {
            writer.text(clip.name);
            writer.pod(clip.duration);
            writer.u32(static_cast<std::uint32_t>(clip.channels.size()));
            for (const types::AnimationChannelData &channel : clip.channels) {
                writer.text(channel.target);
                writer.pod(channel.property);
                writer.pod(channel.interpolation);
                writer.vec(channel.times);
                writer.vec(channel.values);
            }
            writer.u32(static_cast<std::uint32_t>(clip.rest.size()));
            for (const types::AnimationRestData &rest : clip.rest) {
                writer.text(rest.target);
                writer.pod(rest.translation);
                writer.pod(rest.rotation);
                writer.pod(rest.scale);
                writer.pod(rest.parentRotation);
            }
        }
        // Morph targets last, and only when some mesh has them: a bundle
        // without any is byte for byte what it was before they existed.
        bool morphs = false;
        for (const types::MeshData &mesh : bundle.meshes) morphs = morphs || !mesh.morphs.empty();
        if (morphs)
            for (const types::MeshData &mesh : bundle.meshes) {
                writer.u32(static_cast<std::uint32_t>(mesh.morphs.size()));
                for (const types::MorphTargetData &morph : mesh.morphs) {
                    writer.text(morph.name);
                    writer.vec(morph.vertices);
                    writer.vec(morph.offsets);
                }
            }
        return std::move(writer.out);
    }

    types::VisualAssetBundle readBundle(const std::string_view data,
                                         const std::function<void(float)> &progress) {
        Reader reader{data};
        types::VisualAssetBundle bundle;
        bundle.name = reader.text();

        const std::uint32_t imageCount = reader.u32();
        bundle.images.reserve(imageCount);
        for (std::uint32_t i = 0; i < imageCount; ++i) {
            types::ImageData image;
            image.name = reader.text();
            image.mimeType = reader.text();
            image.width = reader.u32();
            image.height = reader.u32();
            const bool encoded = reader.pod<std::uint8_t>() != 0;
            (encoded ? image.encoded : image.rgbaPixels) = reader.vec<std::uint8_t>();
            bundle.images.push_back(std::move(image));
        }

        bundle.samplers = reader.vec<types::SamplerData>();
        bundle.textures = reader.vec<types::TextureData>();

        const std::uint32_t materialCount = reader.u32();
        bundle.materials.reserve(materialCount);
        for (std::uint32_t i = 0; i < materialCount; ++i)
            bundle.materials.push_back(readMaterial(reader));

        const std::uint32_t meshCount = reader.u32();
        bundle.meshes.reserve(meshCount);
        for (std::uint32_t i = 0; i < meshCount; ++i) {
            types::MeshData mesh;
            const auto vertices = reader.vec<CookedVertex>();
            mesh.vertices.reserve(vertices.size());
            for (const auto &vertex : vertices)
                mesh.vertices.emplace_back(vertex.position, vertex.normal, vertex.uv, vertex.tangent, vertex.uv1);
            mesh.indices = reader.vec<std::uint32_t>();
            const std::uint32_t primitiveCount = reader.u32();
            mesh.primitives.reserve(primitiveCount);
            for (std::uint32_t p = 0; p < primitiveCount; ++p) {
                types::MeshPrimitiveData primitive;
                primitive.firstIndex = reader.u32();
                primitive.indexCount = reader.u32();
                primitive.materialIndex = reader.opt<std::uint32_t>();
                mesh.primitives.push_back(primitive);
            }
            bundle.meshes.push_back(std::move(mesh));
        }

        const std::uint32_t objectCount = reader.u32();
        bundle.objects.reserve(objectCount);
        for (std::uint32_t i = 0; i < objectCount; ++i) {
            types::SceneObjectData object;
            object.meshIndex = reader.u32();
            object.worldTransform = reader.pod<glm::mat4>();
            object.name = reader.text();
            bundle.objects.push_back(std::move(object));
        }

        const std::uint32_t cameraCount = reader.u32();
        bundle.cameras.reserve(cameraCount);
        for (std::uint32_t i = 0; i < cameraCount; ++i) {
            types::SceneCameraData camera;
            camera.view = reader.pod<glm::mat4>();
            camera.projection = reader.pod<glm::mat4>();
            camera.name = reader.text();
            bundle.cameras.push_back(std::move(camera));
        }
        bundle.activeCameraIndex = reader.opt<std::uint32_t>();

        for (types::MeshData &mesh : bundle.meshes) {
            mesh.skin = reader.vec<types::SkinVertex>();
            if (!mesh.skin.empty() && mesh.skin.size() != mesh.vertices.size())
                throw std::runtime_error("cooked mesh skin does not match its vertices");
        }
        for (types::SceneObjectData &object : bundle.objects)
            object.skinIndex = reader.opt<std::uint32_t>();

        const std::uint32_t skinCount = reader.u32();
        bundle.skins.reserve(skinCount);
        for (std::uint32_t i = 0; i < skinCount; ++i) {
            types::SkinData skin;
            skin.name = reader.text();
            skin.skeletonRoot = reader.pod<glm::mat4>();
            const std::uint32_t jointCount = reader.u32();
            skin.joints.reserve(jointCount);
            for (std::uint32_t j = 0; j < jointCount; ++j) {
                types::JointData joint;
                joint.name = reader.text();
                joint.parent = reader.opt<std::uint32_t>();
                joint.translation = reader.pod<glm::vec3>();
                joint.rotation = reader.pod<glm::quat>();
                joint.scale = reader.pod<glm::vec3>();
                joint.inverseBind = reader.pod<glm::mat4>();
                skin.joints.push_back(std::move(joint));
            }
            bundle.skins.push_back(std::move(skin));
        }

        const std::uint32_t clipCount = reader.u32();
        bundle.animations.reserve(clipCount);
        for (std::uint32_t i = 0; i < clipCount; ++i) {
            types::AnimationClipData clip;
            clip.name = reader.text();
            clip.duration = reader.pod<float>();
            const std::uint32_t channelCount = reader.u32();
            clip.channels.reserve(channelCount);
            for (std::uint32_t c = 0; c < channelCount; ++c) {
                types::AnimationChannelData channel;
                channel.target = reader.text();
                channel.property = reader.pod<types::AnimationProperty>();
                channel.interpolation = reader.pod<types::AnimationInterpolation>();
                channel.times = reader.vec<float>();
                channel.values = reader.vec<glm::vec4>();
                clip.channels.push_back(std::move(channel));
            }
            const std::uint32_t restCount = reader.u32();
            clip.rest.reserve(restCount);
            for (std::uint32_t r = 0; r < restCount; ++r) {
                types::AnimationRestData rest;
                rest.target = reader.text();
                rest.translation = reader.pod<glm::vec3>();
                rest.rotation = reader.pod<glm::quat>();
                rest.scale = reader.pod<glm::vec3>();
                rest.parentRotation = reader.pod<glm::quat>();
                clip.rest.push_back(std::move(rest));
            }
            bundle.animations.push_back(std::move(clip));
        }
        if (reader.at != data.size())
            for (types::MeshData &mesh : bundle.meshes) {
                const std::uint32_t morphCount = reader.u32();
                for (std::uint32_t m = 0; m < morphCount; ++m) {
                    types::MorphTargetData morph;
                    morph.name = reader.text();
                    morph.vertices = reader.vec<std::uint32_t>();
                    morph.offsets = reader.vec<glm::vec3>();
                    if (morph.vertices.size() != morph.offsets.size() ||
                        std::ranges::any_of(morph.vertices, [&](const std::uint32_t v) { return v >= mesh.vertices.size(); }))
                        throw std::runtime_error("cooked morph target does not match its mesh");
                    mesh.morphs.push_back(std::move(morph));
                }
            }
        if (reader.at != data.size())
            throw std::runtime_error("cooked asset has trailing data");
        assets::decodeImages(bundle.images, assets::ImageStorage::Pixels, progress);
        return bundle;
    }
}
