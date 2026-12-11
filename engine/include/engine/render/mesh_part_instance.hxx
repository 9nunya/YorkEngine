#ifndef YORK_ENGINE_MESH_PART_INSTANCE_HXX
#define YORK_ENGINE_MESH_PART_INSTANCE_HXX

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "engine/animation/skeleton.hxx"
#include "engine/render/base_part.hxx"

namespace york::engine {
    class MeshPartInstance : public BasePart {
    public:
        explicit MeshPartInstance(render::MeshId mesh, std::string name = {});
        ~MeshPartInstance() override;

        [[nodiscard]] render::MeshId mesh() const noexcept { return mesh_; }
        void setMesh(render::MeshId mesh);

        // Stable project asset ID (.yorkasset sidecar) the mesh came from.
        // This, not the GPU MeshId, is what a scene saves; empty for meshes
        // uploaded directly by code.
        [[nodiscard]] const std::string &meshAsset() const noexcept { return meshAsset_; }
        void setMeshAsset(std::string assetId, render::MeshId mesh,
                          std::shared_ptr<const SkinnedMeshSource> skin = nullptr);

        // Extents of the mesh in its own units (before Size), recorded at
        // import. Without them bounds fall back to the Size box.
        [[nodiscard]] const std::optional<LocalBounds> &meshBounds() const noexcept { return meshBounds_; }
        void setMeshBounds(std::optional<LocalBounds> bounds) { meshBounds_ = bounds; }
        // A skinned part measures its current pose; otherwise meshBounds.
        [[nodiscard]] LocalBounds localBounds() const override;

        // ---- Skinning ------------------------------------------------------
        // A MeshPart whose asset mesh has a skin deforms with its pose. The
        // pose starts at the skeleton's rest and is what an Animator writes.
        [[nodiscard]] const std::shared_ptr<const SkinnedMeshSource> &skin() const noexcept { return skin_; }
        [[nodiscard]] bool skinned() const noexcept { return skin_ != nullptr; }
        void setSkin(std::shared_ptr<const SkinnedMeshSource> skin);

        [[nodiscard]] std::optional<uint32_t> findJoint(std::string_view name) const;
        [[nodiscard]] const JointTransform &jointLocal(uint32_t joint) const { return pose_.at(joint); }
        void setJointLocal(uint32_t joint, const JointTransform &local);
        void resetPose();
        // Model-space (part-local, before Size) and world frames of a joint
        // for the current pose; bring weapons or effects to a hand bone.
        [[nodiscard]] glm::mat4 jointModelMatrix(uint32_t joint);
        [[nodiscard]] PFrame jointWorldPFrame(uint32_t joint);

        // Recomputes the deformed vertices when the pose changed. Called once
        // per frame before rendering; cheap when nothing moved.
        void updateSkinning();
        // Closest deformed surface vertex to a world point, and its world frame.
        [[nodiscard]] std::optional<uint32_t> closestSkinVertex(glm::vec3 point);
        [[nodiscard]] PFrame skinVertexWorldPFrame(uint32_t vertex);
        // Paint a soft, persistent tint on the current skin surface. The tint
        // is stored per mesh instance and follows subsequent deformations.
        void paintSkin(glm::vec3 worldPoint, float radius, glm::vec3 tint, float strength);
        void clearSkinPaint();
        // Hides this skin wherever `garment` (a skinned part on the same
        // skeleton, so sharing this bind space) covers it: a vertex is
        // covered when the line along its normal crosses a garment triangle
        // within `reach` metres outside it. Hidden skin is discarded when drawn, so it
        // never shows through clothes however the pose bends them. Kept per
        // garment: showHidden(garment) restores that garment's skin, and
        // showHidden(nullptr) all of it. Returns the vertices now hidden.
        std::size_t hideUnder(const MeshPartInstance &garment, float reach = 0.05f);
        void showHidden(const MeshPartInstance *garment);
        [[nodiscard]] std::size_t hiddenVertexCount() const noexcept;
        // Deform a hand whose bind-space joint Y runs from wrist to fingers.
        // Distances are metres; direction chooses which side the fingers curl toward.
        void setHandCurl(std::string_view joint, float amount, float direction = 1.0f);
        [[nodiscard]] bool skinningDirty() const noexcept { return poseDirty_; }
        // True when the next updateSkinning writes into the existing deformed
        // buffer (no reallocation, so no VisualChanged): it then touches only
        // this mesh's own data and may run on a worker thread.
        [[nodiscard]] bool skinsInPlace() const noexcept {
            return skin_ != nullptr && !deformed_.empty() && deformed_.size() == skin_->vertices.size();
        }

        // ---- Cloth ---------------------------------------------------------
        // A skinned garment whose mesh authors a max distance per vertex
        // (TEXCOORD_1.x, metres; .y = 1 on the outer surface, 0 on the inner
        // shell and rims of a solidified garment) can move as cloth: each
        // vertex is a particle with inertia and gravity, held to its skinned
        // position within its max distance (0 = moves only with the bones:
        // collars, waistbands, cuffs), kept from stretching along the mesh
        // edges, and never pushed inside its skinned surface (the body sits
        // under that). The mesh is authored already hanging on an upright
        // body, so gravity pulls only as the pose leaves that (a lean, a
        // fall); motion and inertia make the rest of the swing. The inner shell and rims follow the outer surface
        // vertex nearest them, so the fabric keeps its thickness.
        // enableCloth returns false (and stays off) when the mesh authors no
        // max distance. stepCloth(dt) advances it; the AnimationSystem calls
        // it once per rendered frame.
        struct ClothSettings {
            float maxDistanceScale{1.0f}; // scales every authored max distance
            float gravity{9.81f};         // m/s^2; acts as the pose departs from the upright one the drape baked in
            float damping{0.06f};         // fraction of velocity lost per 1/60 s
            float inertia{0.6f};          // 0 = the cloth moves with the body, 1 = fully in the World
            float shape{0.015f};           // pull back toward the skinned shape per 1/60 s
            float stretch{0.3f};           // 0..1 resistance to edges lengthening (knits give, denim does not)
            float compression{0.25f};     // 0..1 resistance to edges shortening
            int iterations{2};            // constraint passes per substep
        };
        bool enableCloth(const ClothSettings &settings);
        bool enableCloth() { return enableCloth(ClothSettings{}); }
        void disableCloth();
        [[nodiscard]] bool clothEnabled() const noexcept { return cloth_ != nullptr; }
        [[nodiscard]] std::size_t clothParticleCount() const noexcept;
        // Mean and largest distance (m) of the free cloth from its skinned
        // position after the last step: how much the fabric is moving.
        [[nodiscard]] glm::vec2 clothMotion() const noexcept;
        [[nodiscard]] ClothSettings clothSettings() const;
        void setClothSettings(const ClothSettings &settings);
        // Snaps every particle back onto the skinned pose (after a teleport).
        void resetCloth();
        void stepCloth(float deltaSeconds);

        [[nodiscard]] render::RenderItem visualTransform() const override;

        // Fired after setSkin (a new skeleton, or none).
        Event<> SkinChanged;

    protected:
        [[nodiscard]] render::MeshId meshId() const noexcept override { return mesh_; }

    private:
        void updateModelMatrices();

        render::MeshId mesh_;
        std::string meshAsset_;
        std::optional<LocalBounds> meshBounds_;
        std::shared_ptr<const SkinnedMeshSource> skin_;
        std::vector<JointTransform> pose_;
        std::vector<glm::mat4> modelMatrices_;
        std::vector<glm::mat4> skinMatrices_;
        std::vector<types::Vertex> deformed_;
        std::vector<types::Vertex> handVertices_;
        std::vector<glm::vec4> skinPaint_;
        // Per hiding garment (by address, never dereferenced): its covered
        // vertices. hiddenCount_ counts the garments covering each vertex.
        std::vector<std::pair<const void *, std::vector<uint32_t>>> hiders_;
        std::vector<uint16_t> hiddenCount_;
        [[nodiscard]] glm::vec4 vertexColor(std::size_t index) const;
        void refreshColors();
        struct HandCurl { uint32_t joint; float amount; float direction; };
        std::vector<HandCurl> handCurls_;
        bool poseDirty_{false};
        bool matricesDirty_{false};

        struct Cloth;
        std::unique_ptr<Cloth> cloth_;
        void applyCloth();
    };
}

#endif // YORK_ENGINE_MESH_PART_INSTANCE_HXX
