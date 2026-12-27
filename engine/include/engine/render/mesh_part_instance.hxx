#ifndef YORK_ENGINE_MESH_PART_INSTANCE_HXX
#define YORK_ENGINE_MESH_PART_INSTANCE_HXX

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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
        // Reshapes this part alone: its mesh's morph targets blended at these
        // weights (every other at 0; none at all restores the mesh). Colliders,
        // wounds, hidden skin and cloth then all see the new shape. The pose
        // is kept; hidden skin, cloth, wounds and hand curls start over, as
        // they were worked out on the old shape. Meant for when a character is
        // built, not for every frame. Unknown names are ignored.
        void setMorphs(std::span<const std::pair<std::string, float>> weights);

        // Worn on `body`, a skinned part: takes its pose every frame, joint by
        // joint by name (its own joints the body has not got stay as they
        // are). Clothes, hair and eyes then need no posing of their own. Null
        // stops. Either part may be destroyed first. Position follows as for
        // any other child: parent the garment to the body for that.
        void wearOn(MeshPartInstance *body);
        [[nodiscard]] MeshPartInstance *wornOn() const noexcept { return wornOn_; }
        // Copies the body's pose if it moved since the last copy.
        void adoptPose();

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
        // Points whose convex hull is the shape of the skin a joint carries: the bind-pose
        // vertices it moves by at least `minWeight`, in the joint's own frame (times Size).
        // Cut down to the extreme point along a fixed set of directions, so a few dozen at most.
        // A collider built from them is the visible mesh's own shape for that bone.
        [[nodiscard]] std::vector<glm::vec3> boneHullPoints(uint32_t joint, float minWeight = 0.5f) const;
        // The skin one joint carries as a convex solid for liquid to collide with:
        // the bind-pose vertices it moves by at least half, bounded by their extreme
        // along 26 directions, as planes (xyz unit normal, w offset) in the joint's own
        // frame (times Size). `radius` holds the points from the joint's origin. Built
        // once per skin and Size; joints carrying fewer than four vertices have none.
        struct BoneHull {
            uint32_t joint{};
            float radius{};
            std::vector<glm::vec4> planes;
        };
        [[nodiscard]] const std::vector<BoneHull> &boneHulls() const;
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
        // Whether a garment covers this skin vertex (hideUnder).
        [[nodiscard]] bool skinVertexHidden(uint32_t vertex) const noexcept;
        // Deform a hand whose bind-space joint Y runs from wrist to fingers.
        // Distances are metres; direction chooses which side the fingers curl toward.
        void setHandCurl(std::string_view joint, float amount, float direction = 1.0f);
        [[nodiscard]] bool skinningDirty() const noexcept {
            return skinsOnGpu() ? drawDirty_ || bind_ == nullptr : poseDirty_;
        }
        // Whether the renderer deforms skinned meshes itself. Then a frame works out only the
        // joints' matrices, and the vertices are deformed here just for who asks about them
        // (closestSkinVertex and the like). Off without a renderer; cloth never does.
        static void setGpuSkinning(bool enabled) noexcept { gpuSkinning_ = enabled; }
        [[nodiscard]] bool skinsOnGpu() const noexcept { return gpuSkinning_ && skin_ != nullptr && cloth_ == nullptr; }
        // What a frame needs of this mesh's pose: its matrices, or its deformed vertices.
        // On the GPU the draw list has to hear of it (VisualChanged) from the caller, which may
        // be running this on a worker.
        void prepareSkin();
        // True when the next updateSkinning writes into the existing deformed
        // buffer (no reallocation, so no VisualChanged): it then touches only
        // this mesh's own data and may run on a worker thread.
        [[nodiscard]] bool skinsInPlace() const noexcept {
            if (skinsOnGpu()) return bind_ != nullptr;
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
            // How strictly it is kept from sinking inside its own skinned
            // surface: 1 for a garment (the body is under that), 0 for hair,
            // whose cards face every way.
            float backstop{1.0f};
            // Above 0, it is kept this far (m) outside the body it is worn on
            // (wearOn): the hull of every bone's skin.
            float bodyMargin{0.0f};
            // Hair: each point hangs from the nearest held one by as much as lies
            // between them along the mesh, wherever that lets it fall, and only
            // what lies close to where it is held keeps its shape.
            bool strands{false};
        };
        // The ground free cloth comes to rest on: a plane in the World, or none.
        void setClothFloor(const glm::vec3 &point, const glm::vec3 &normal);
        void clearClothFloor() noexcept;
        // Reads where the body it is worn on stands, for the next stepCloth to
        // keep it out of (bodyMargin). On the owning thread: the body is shared.
        void prepareCloth();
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

        // ---- Stains --------------------------------------------------------
        // Lays a stain (blood, mud, water) into this part's UV-space stain
        // atlas, which the renderer keeps per part and samples at uv0: a soft
        // patch `radius` metres around `worldPoint` of linear albedo `color`,
        // adding `amount` (0..1) coverage at its centre, `wetness` (0..1)
        // wet. The point is taken into the part's model space now, so the
        // stain stays where it landed as the part moves or deforms. On a
        // skinned part it is moved onto the nearest surface vertex. Queued
        // until the next rendered frame takes it (takeStains). Ignored while
        // StainResolution is 0.
        void stain(glm::vec3 worldPoint, float radius, glm::vec3 color, float amount = 1.0f, float wetness = 1.0f,
                   float residue = 1.0f, float clot = 0.0f, float dryRate = 0.09f);
        // Wipes the atlas (and anything still queued) on the next frame.
        void clearStains();
        // Unique, nonzero once the part was first stained; 0 before.
        [[nodiscard]] uint64_t stainSurface() const noexcept { return stainSurface_; }
        // Atlas edge in texels: 512 for a skinned part and 256 otherwise
        // unless set; 0 turns stains off for the part.
        [[nodiscard]] uint32_t stainResolution() const noexcept;
        void setStainResolution(uint32_t resolution);
        [[nodiscard]] bool stainResolutionAuthored() const noexcept { return stainResolution_.has_value(); }
        // 0..1: how far wetness wicks and spreads through the surface, and how
        // dark it turns soaked. 0.5 for a part moving as cloth and 0.15
        // otherwise unless set.
        [[nodiscard]] float stainAbsorbency() const noexcept;
        void setStainAbsorbency(float absorbency);
        [[nodiscard]] bool stainAbsorbencyAuthored() const noexcept { return stainAbsorbency_.has_value(); }
        // ---- Walking on the skin -------------------------------------------
        // A place on a skinned part's surface: a triangle and where in it.
        // It stays on the same bit of skin through every pose. Only the
        // triangle's three vertices are deformed to find it, so this is cheap
        // however many vertices the mesh has.
        struct SkinPoint {
            uint32_t triangle{0};
            glm::vec3 weights{1.0f, 0.0f, 0.0f}; // of its corners, summing to 1
        };
        struct SkinPlace {
            glm::vec3 position{0.0f}; // World
            glm::vec3 normal{0.0f, 1.0f, 0.0f};
        };
        // Brings the joints up to the pose; once before a batch of the calls below.
        void prepareSkinPoints();
        [[nodiscard]] SkinPlace skinPlace(const SkinPoint &point) const;
        [[nodiscard]] std::optional<SkinPoint> skinPointAtVertex(uint32_t vertex) const;
        // The nearest point of the skin round `joint` to a World point, within `reach` metres.
        [[nodiscard]] std::optional<SkinPoint> skinPointNear(uint32_t joint, glm::vec3 worldPoint, float reach) const;
        // Moves along the surface by `distance` metres in `direction` (World; its
        // part in the surface counts), over triangle edges and UV seams. False when
        // it stopped at an edge of the mesh, or where the next triangle would take
        // it back. `direction` comes back turned into the surface it ended on.
        bool walkSkin(SkinPoint &point, glm::vec3 &direction, float distance) const;
        // The mesh's primitive (0-based) a triangle belongs to.
        [[nodiscard]] uint32_t trianglePrimitive(uint32_t triangle) const;
        // The same at a point of the skin (see SkinPoint), without looking for it.
        void stainAt(const SkinPoint &point, float radius, glm::vec3 color, float amount, float wetness,
                     float residue, float clot, float dryRate);

        // What is queued for the next frame.
        [[nodiscard]] std::span<const render::StainImpact> pendingStains() const noexcept { return pendingStains_; }
        [[nodiscard]] bool stainClearPending() const noexcept { return stainClear_; }
        // Appends the queued impacts to `out` and empties the queue; returns
        // whether the atlas is to be wiped first.
        bool takeStains(std::vector<render::StainImpact> &out);
        // Most impacts queued between two frames; later ones are dropped.
        static constexpr std::size_t kMaxPendingStains = 256;

        [[nodiscard]] render::RenderItem visualTransform() const override;

        // ---- Wounds --------------------------------------------------------
        // One image cell laid on the skin round a vertex. Unlike a stain it is
        // placed on the resting shape, so it holds still through every pose.
        struct Wound {
            uint32_t vertex{0};
            glm::vec2 size{0.0f};        // m
            glm::vec3 down{0.0f, -1.0f, 0.0f}; // resting direction the cell's bottom points
            float angle{0.0f};           // rad, turned about the surface after that
            float shift{0.0f};           // m its middle lies down from the vertex
            glm::vec4 cell{0.0f, 0.0f, 1.0f, 1.0f};
            float amount{1.0f};
            float wetness{1.0f};
            float relief{0.0f};          // m
            std::optional<uint32_t> primitive; // kept to this one; none: whatever it reaches
        };
        // Replaces every wound. `resolutions` is the map size per primitive
        // (the last one stands for the rest). No wounds clears them; a sheet
        // with none still loads its images, ready for the first.
        void setWounds(std::shared_ptr<const render::WoundSheet> sheet, std::span<const Wound> wounds,
                       std::span<const uint32_t> resolutions);
        [[nodiscard]] const std::shared_ptr<const render::WoundLayer> &wounds() const noexcept { return wounds_; }
        // A world direction as the resting mesh has it at a skin vertex.
        [[nodiscard]] glm::vec3 restDirection(uint32_t vertex, glm::vec3 worldDirection);
        // Which primitive (0-based) of the mesh a skin vertex belongs to.
        [[nodiscard]] uint32_t skinVertexPrimitive(uint32_t vertex) const;

        // Fired when the queue goes from empty to holding a stain or a clear.
        Event<> StainsPending;

        // Fired after setSkin (a new skeleton, or none).
        Event<> SkinChanged;

    protected:
        [[nodiscard]] render::MeshId meshId() const noexcept override { return mesh_; }

    private:
        void updateModelMatrices();
        void bendHands();
        void publishBind();
        // The mesh at rest changed (its shape, a hand, what is hidden): the GPU needs it again.
        void restChanged() noexcept { bind_.reset(); }

        inline static bool gpuSkinning_{false};
        std::shared_ptr<const render::SkinBind> bind_;
        glm::vec3 rigidLow_{0.0f}, rigidHigh_{0.0f}; // round the vertices no joint moves; low > high without any
        std::vector<float> jointReach_; // per joint, how far from it its vertices rest
        glm::vec4 skinBounds_{0.0f};
        bool drawDirty_{false}; // the pose changed since prepareSkin

        MeshPartInstance *wornOn_{nullptr};
        std::vector<MeshPartInstance *> wearers_; // parts whose wornOn_ is this one
        // Per own joint, the body's joint of that name (or none), for this pair of skeletons.
        std::vector<std::optional<uint32_t>> wornJoints_;
        const Skeleton *wornSkeleton_{nullptr};
        std::uint64_t adopted_{0}; // the body's revisionClock_ last copied

        render::MeshId mesh_;
        std::string meshAsset_;
        std::optional<LocalBounds> meshBounds_;
        std::shared_ptr<const SkinnedMeshSource> skin_;
        std::shared_ptr<const SkinnedMeshSource> unmorphed_; // the mesh's own shape while setMorphs replaces it
        std::vector<JointTransform> pose_;
        std::vector<glm::mat4> modelMatrices_;
        // Per joint: the revision of its local transform, the one its matrix was last built
        // from, the parent's model revision it was built against, and its own model revision.
        // A matrix is rebuilt only when its local or its parent's model changed.
        std::vector<std::uint64_t> localRevision_, builtLocalRevision_, builtParentRevision_, modelRevision_;
        std::uint64_t revisionClock_{0};
        void evaluateJoint(uint32_t joint);
        std::vector<glm::mat4> skinMatrices_;
        mutable std::vector<BoneHull> boneHulls_;
        mutable glm::vec3 boneHullSize_{0.0f};
        mutable bool boneHullsBuilt_{false};
        std::vector<types::Vertex> deformed_;
        std::vector<types::Vertex> handVertices_;
        // Per hiding garment (by address, never dereferenced): its covered
        // vertices. hiddenCount_ counts the garments covering each vertex.
        std::vector<std::pair<const void *, std::vector<uint32_t>>> hiders_;
        std::vector<uint16_t> hiddenCount_;
        [[nodiscard]] glm::vec4 vertexColor(std::size_t index) const;
        void refreshColors();
        struct HandCurl { uint32_t joint; float amount; float direction; };
        std::vector<HandCurl> handCurls_;
        bool curlsDirty_{false};
        bool poseDirty_{false};
        bool matricesDirty_{false};

        uint64_t stainSurface_{0};
        std::optional<uint32_t> stainResolution_;
        std::optional<float> stainAbsorbency_;
        std::vector<render::StainImpact> pendingStains_;
        bool stainClear_{false};
        std::shared_ptr<const render::WoundLayer> wounds_;
        uint64_t woundSurface_{0};
        struct WoundGrid;
        std::shared_ptr<const WoundGrid> woundGrid_;
        // Per triangle edge (3 a triangle), the triangle across it; found once per mesh.
        struct SkinTopology;
        mutable std::shared_ptr<const SkinTopology> topology_;
        [[nodiscard]] const SkinTopology &topology() const;
        // A corner of a triangle as the pose has it, in World.
        [[nodiscard]] glm::vec3 skinCorner(uint32_t vertex, glm::vec3 *normal) const;

        struct Cloth;
        std::unique_ptr<Cloth> cloth_;
        void applyCloth();
    };
}

#endif // YORK_ENGINE_MESH_PART_INSTANCE_HXX
