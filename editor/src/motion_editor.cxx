#include "editor/editor_app.hxx"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <system_error>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "assets/gltf_importer.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/animation/motion_import.hxx"
#include "engine/animation/skeleton.hxx"
#include "engine/core/world/world.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/scene/scene_document.hxx"
#include "ui/theme.hxx"
#include "ui/widgets.hxx"

namespace york::editor {
    namespace fs = std::filesystem;
    using engine::Instance;
    using engine::MeshPartInstance;
    using engine::MotionDatabase;
    namespace theme = ui::theme;

    namespace {
        [[nodiscard]] std::string fullName(const Instance &instance) {
            std::string name = instance.name();
            for (const Instance *parent = instance.parent(); parent != nullptr && parent->parent() != nullptr;
                 parent = parent->parent())
                name = parent->name() + "." + name;
            return name;
        }

        [[nodiscard]] float motionRangeSeconds(const MotionDatabase::Range &range, const float frameTime) {
            return std::max(0.0f, static_cast<float>(range.end - range.begin - 1) * frameTime);
        }

        [[nodiscard]] std::string uniqueRangeName(const std::vector<MotionDatabase::Range> &ranges,
                                                  std::string base) {
            if (base.empty())
                base = "Range";
            const auto taken = [&](const std::string &candidate) {
                return std::any_of(ranges.begin(), ranges.end(),
                                   [&](const MotionDatabase::Range &range) { return range.name == candidate; });
            };
            if (!taken(base))
                return base;
            for (int suffix = 2;; ++suffix) {
                const std::string candidate = base + " " + std::to_string(suffix);
                if (!taken(candidate))
                    return candidate;
            }
        }

        [[nodiscard]] std::size_t matchedJoints(const MotionDatabase &database, const MeshPartInstance &rig) {
            if (!rig.skinned())
                return 0;
            std::size_t matched = 0;
            for (const std::string &joint : database.jointNames())
                if (rig.skin()->skeleton->findJoint(joint))
                    ++matched;
            return matched;
        }

        [[nodiscard]] MeshPartInstance *bestMotionRig(engine::World &world, const MotionDatabase &database,
                                                      std::size_t &matchedOut) {
            MeshPartInstance *best = nullptr;
            std::size_t bestMatched = 0;
            for (Instance *instance : world.descendants()) {
                auto *part = dynamic_cast<MeshPartInstance *>(instance);
                if (part == nullptr || !part->skinned())
                    continue;
                const std::size_t matched = matchedJoints(database, *part);
                if (best == nullptr || matched > bestMatched) {
                    best = part;
                    bestMatched = matched;
                }
            }
            matchedOut = bestMatched;
            return best;
        }
    }

    void EditorApp::resetMotionEditor() {
        stopMotionPreview();
        motionOpen_ = false;
        motionAsset_.clear();
        motionPath_.clear();
        motionDraft_ = {};
        motionDatabase_.reset();
        motionDirty_ = false;
        motionConfirmClose_ = false;
        motionConfirmRevert_ = false;
        motionError_.clear();
        motionStatus_.clear();
        motionRange_ = -1;
        motionTime_ = 0.0f;
        motionPlaying_ = false;
        motionLoop_ = true;
        motionSpeed_ = 1.0f;
        motionRigPath_.clear();
        motionAuthorRigPath_.clear();
        motionImportAsset_.clear();
        motionImportClip_ = 0;
        motionImportName_.clear();
    }

    void EditorApp::openMotionAsset(const std::string &assetId) {
        if (session_ == nullptr)
            return;
        stopAnimationPreview();
        stopMotionPreview();
        animationWorkspace_ = AnimationWorkspace::Motion;
        Panel &state = panel("animation");
        state.visible = true;
        persistPanels();
        try {
            const auto record = session_->assets().find(assetId);
            if (!record || record->type != "motion")
                throw std::runtime_error("asset is not a .yorkmotion database");
            MotionDatabase database = MotionDatabase::parse(
                engine::scene::readFile(session_->project().resolve(record->source)));
            motionDraft_ = database.toData();
            motionDatabase_ = std::make_shared<const MotionDatabase>(std::move(database));
            motionOpen_ = true;
            motionAsset_ = record->id;
            motionPath_ = record->source.generic_string();
            motionDirty_ = false;
            motionConfirmClose_ = false;
            motionConfirmRevert_ = false;
            motionError_.clear();
            motionRange_ = motionDraft_.ranges.empty() ? -1 : 0;
            motionTime_ = 0.0f;
            motionPlaying_ = false;
            motionSpeed_ = 1.0f;
            motionLoop_ = true;
            motionImportAsset_.clear();
            motionImportClip_ = 0;
            motionImportName_ = record->source.stem().string();

            std::size_t matched = 0;
            if (MeshPartInstance *rig = bestMotionRig(engine_.world(), *motionDatabase_, matched);
                rig != nullptr && matched > 0) {
                motionAuthorRigPath_ = pathOf(*rig);
                motionRigPath_ = motionAuthorRigPath_;
                session_->select(rig);
            } else {
                motionAuthorRigPath_.clear();
                motionRigPath_.clear();
            }
            motionStatus_ = "Opened " + record->source.filename().string() + ".";
            log_.info(LogSource::Assets, "Opened motion database " + motionPath_);
        } catch (const std::exception &error) {
            motionOpen_ = false;
            motionDatabase_.reset();
            motionDraft_ = {};
            motionError_ = std::string{"Cannot open motion database: "} + error.what();
            log_.error(LogSource::Assets, motionError_);
        }
    }

    void EditorApp::refreshMotionDatabase() {
        if (!motionOpen_) {
            motionDatabase_.reset();
            return;
        }
        try {
            motionDatabase_ = std::make_shared<const MotionDatabase>(motionDraft_);
            motionError_.clear();
        } catch (const std::exception &error) {
            motionDatabase_.reset();
            motionError_ = std::string{"Cannot preview motion database: "} + error.what();
        }
    }

    void EditorApp::saveMotionDatabase() {
        if (session_ == nullptr || !motionOpen_ || motionAsset_.empty())
            return;
        try {
            const auto record = session_->assets().find(motionAsset_);
            if (!record || record->type != "motion")
                throw std::runtime_error("the motion database asset no longer exists");
            const std::string bytes = engine::serializeMotionDatabase(motionDraft_);
            // Parse the bytes before writing: the same check a runtime load
            // performs, so a bad edit is never left on disk.
            (void)MotionDatabase::parse(bytes);
            engine::scene::writeFileAtomically(session_->project().resolve(record->source), bytes);
            session_->assets().inspect(*record);
            engine_.forgetMotionDatabase(record->id);
            motionDirty_ = false;
            motionConfirmClose_ = false;
            motionConfirmRevert_ = false;
            motionStatus_ = "Saved " + record->source.filename().string() + " (" +
                            std::to_string(motionDraft_.hips.size()) + " frames, " +
                            std::to_string(motionDraft_.ranges.size()) + " ranges).";
            animationAssetsNextScan_ = {};
            nextAssetScan_ = {};
            refreshMotionDatabase();
            log_.info(LogSource::Assets, motionStatus_);
        } catch (const std::exception &error) {
            motionError_ = std::string{"Cannot save motion database: "} + error.what();
            log_.error(LogSource::Assets, motionError_);
        }
    }

    void EditorApp::duplicateMotionRange() {
        if (!motionOpen_ || motionRange_ < 0 ||
            static_cast<std::size_t>(motionRange_) >= motionDraft_.ranges.size())
            return;
        const MotionDatabase::Range source = motionDraft_.ranges[static_cast<std::size_t>(motionRange_)];
        const std::size_t joints = motionDraft_.joints.size();
        const std::size_t features = motionDraft_.featureCount;
        const std::size_t begin = source.begin;
        const std::size_t end = source.end;
        // Copy the slices before appending: insert() from a vector's own
        // iterators is not defined once it reallocates.
        const std::vector<glm::vec3> hips(motionDraft_.hips.begin() + static_cast<std::ptrdiff_t>(begin),
                                          motionDraft_.hips.begin() + static_cast<std::ptrdiff_t>(end));
        const std::vector<glm::quat> rotations(
            motionDraft_.rotations.begin() + static_cast<std::ptrdiff_t>(begin * joints),
            motionDraft_.rotations.begin() + static_cast<std::ptrdiff_t>(end * joints));
        const std::vector<glm::vec3> velocity(
            motionDraft_.rootVelocity.begin() + static_cast<std::ptrdiff_t>(begin),
            motionDraft_.rootVelocity.begin() + static_cast<std::ptrdiff_t>(end));
        const std::vector<float> yawRate(motionDraft_.rootYawRate.begin() + static_cast<std::ptrdiff_t>(begin),
                                         motionDraft_.rootYawRate.begin() + static_cast<std::ptrdiff_t>(end));
        const std::vector<std::uint8_t> contacts(
            motionDraft_.contacts.begin() + static_cast<std::ptrdiff_t>(begin),
            motionDraft_.contacts.begin() + static_cast<std::ptrdiff_t>(end));
        const std::vector<float> featureSlice(
            motionDraft_.features.begin() + static_cast<std::ptrdiff_t>(begin * features),
            motionDraft_.features.begin() + static_cast<std::ptrdiff_t>(end * features));
        const auto base = static_cast<uint32_t>(motionDraft_.hips.size());
        const auto count = static_cast<uint32_t>(end - begin);
        motionDraft_.hips.insert(motionDraft_.hips.end(), hips.begin(), hips.end());
        motionDraft_.rotations.insert(motionDraft_.rotations.end(), rotations.begin(), rotations.end());
        motionDraft_.rootVelocity.insert(motionDraft_.rootVelocity.end(), velocity.begin(), velocity.end());
        motionDraft_.rootYawRate.insert(motionDraft_.rootYawRate.end(), yawRate.begin(), yawRate.end());
        motionDraft_.contacts.insert(motionDraft_.contacts.end(), contacts.begin(), contacts.end());
        motionDraft_.features.insert(motionDraft_.features.end(), featureSlice.begin(), featureSlice.end());
        motionDraft_.ranges.push_back({base, base + count,
                                       uniqueRangeName(motionDraft_.ranges,
                                                       source.name.empty() ? "Range copy" : source.name + " copy")});
        motionRange_ = static_cast<int>(motionDraft_.ranges.size()) - 1;
        motionTime_ = 0.0f;
        motionPlaying_ = false;
        motionDirty_ = true;
        refreshMotionDatabase();
        motionStatus_ = "Duplicated range " + source.name + ".";
    }

    void EditorApp::deleteMotionRange() {
        if (!motionOpen_ || motionDraft_.ranges.size() <= 1 || motionRange_ < 0 ||
            static_cast<std::size_t>(motionRange_) >= motionDraft_.ranges.size())
            return;
        auto &ranges = motionDraft_.ranges;
        auto range = ranges.begin() + motionRange_;
        const std::string name = range->name;
        const std::size_t begin = range->begin;
        const std::size_t end = range->end;
        const std::size_t joints = motionDraft_.joints.size();
        const std::size_t features = motionDraft_.featureCount;
        const auto erase = [](auto &values, const std::size_t from, const std::size_t to) {
            values.erase(values.begin() + static_cast<std::ptrdiff_t>(from),
                         values.begin() + static_cast<std::ptrdiff_t>(to));
        };
        erase(motionDraft_.hips, begin, end);
        erase(motionDraft_.rotations, begin * joints, end * joints);
        erase(motionDraft_.rootVelocity, begin, end);
        erase(motionDraft_.rootYawRate, begin, end);
        erase(motionDraft_.contacts, begin, end);
        erase(motionDraft_.features, begin * features, end * features);
        const auto removed = static_cast<uint32_t>(end - begin);
        for (auto after = range + 1; after != ranges.end(); ++after) {
            after->begin -= removed;
            after->end -= removed;
        }
        ranges.erase(range);
        motionRange_ = std::clamp(motionRange_, 0, static_cast<int>(ranges.size()) - 1);
        motionTime_ = 0.0f;
        motionPlaying_ = false;
        motionDirty_ = true;
        refreshMotionDatabase();
        motionStatus_ = "Deleted range " + name + ".";
    }

    void EditorApp::importMotionClip() {
        if (session_ == nullptr || !motionOpen_ || motionImportAsset_.empty())
            return;
        try {
            if (motionDatabase_ == nullptr)
                refreshMotionDatabase();
            const auto record = session_->assets().find(motionImportAsset_);
            if (!record)
                throw std::runtime_error("the selected animation asset no longer exists");
            types::AnimationClipData clip;
            if (record->type == "animation") {
                clip = engine::parseAnimationDocument(
                    engine::scene::readFile(session_->project().resolve(record->source)));
            } else            if (record->type == "gltf") {
                const auto bundle = assets::GltfImporter{}.load(session_->project().resolve(record->source));
                if (bundle.animations.empty())
                    throw std::runtime_error("the glTF has no animation clips");
                const int index = std::clamp(motionImportClip_, 0,
                                             static_cast<int>(bundle.animations.size()) - 1);
                clip = bundle.animations[static_cast<std::size_t>(index)];
            } else {
                throw std::runtime_error("import a .yorkanim clip or a glTF model");
            }

            MeshPartInstance *rig = nullptr;
            if (!motionRigPath_.empty())
                rig = dynamic_cast<MeshPartInstance *>(resolvePath(engine_.world(), motionRigPath_));
            if (rig == nullptr || !rig->skinned()) {
                std::size_t matched = 0;
                rig = bestMotionRig(engine_.world(), *motionDatabase_, matched);
            }
            if (rig == nullptr || !rig->skinned())
                throw std::runtime_error("add or select a skinned MeshPart that shares the database's joints");

            motionDraft_ = engine::importAnimationIntoMotionDatabase(
                motionDraft_, clip, *rig->skin()->skeleton, motionImportName_);
            motionRange_ = static_cast<int>(motionDraft_.ranges.size()) - 1;
            motionTime_ = 0.0f;
            motionPlaying_ = false;
            motionAuthorRigPath_ = pathOf(*rig);
            motionRigPath_ = motionAuthorRigPath_;
            session_->select(rig);
            motionDirty_ = true;
            refreshMotionDatabase();
            const auto &range = motionDraft_.ranges.back();
            motionStatus_ = "Imported " + record->source.filename().string() + " as range '" + range.name +
                            "' (" + std::to_string(range.end - range.begin) + " frames).";
            log_.info(LogSource::Assets, motionStatus_);
        } catch (const std::exception &error) {
            motionError_ = std::string{"Cannot import animation: "} + error.what();
            log_.error(LogSource::Assets, motionError_);
        }
    }

    void EditorApp::stopMotionPreview() {
        if (!motionRigPath_.empty() && session_ != nullptr) {
            if (auto *rig = dynamic_cast<MeshPartInstance *>(
                    resolvePath(engine_.world(), motionRigPath_)); rig != nullptr && rig->skinned())
                rig->resetPose();
        }
        motionRigPath_.clear();
    }

    void EditorApp::applyMotionPreview() {
        if (!motionDatabase_ || motionRigPath_.empty() || session_ == nullptr)
            return;
        auto *rig = dynamic_cast<MeshPartInstance *>(resolvePath(engine_.world(), motionRigPath_));
        if (rig == nullptr || !rig->skinned())
            return;
        if (motionDraft_.ranges.empty())
            return;
        const MotionDatabase &database = *motionDatabase_;
        const auto index = static_cast<std::size_t>(
            std::clamp(motionRange_, 0, static_cast<int>(motionDraft_.ranges.size()) - 1));
        const MotionDatabase::Range &range = database.ranges()[index];
        const float frameTime = database.frameTime();
        const float last = static_cast<float>(range.end - range.begin - 1);
        const float cursor = frameTime > 0.0f ? std::clamp(motionTime_ / frameTime, 0.0f, last) : 0.0f;
        const auto base = range.begin + static_cast<uint32_t>(std::floor(cursor));
        const uint32_t next = base + 1 < range.end ? base + 1 : base;
        const float fraction = cursor - std::floor(cursor);

        const engine::Skeleton &skeleton = *rig->skin()->skeleton;
        std::vector<engine::JointTransform> pose = skeleton.restPose();
        for (uint32_t joint = 0; joint < database.jointCount(); ++joint) {
            const auto skeletonJoint = skeleton.findJoint(database.jointNames()[joint]);
            if (!skeletonJoint)
                continue;
            engine::JointTransform &local = pose[*skeletonJoint];
            local.rotation = glm::slerp(database.rotation(base, joint), database.rotation(next, joint), fraction);
            if (joint == 0)
                local.translation = glm::mix(database.hipsTranslation(base),
                                             database.hipsTranslation(next), fraction);
        }
        for (std::size_t joint = 0; joint < pose.size(); ++joint)
            rig->setJointLocal(static_cast<uint32_t>(joint), pose[joint]);
        rig->updateSkinning();
    }

    void EditorApp::updateMotionPreview(const float deltaSeconds) {
        if (session_ == nullptr || animationWorkspace_ != AnimationWorkspace::Motion || !motionOpen_ ||
            motionDatabase_ == nullptr) {
            if (!motionRigPath_.empty())
                stopMotionPreview();
            return;
        }
        if (session_->mode() != PlayMode::Edit) {
            stopMotionPreview();
            return;
        }
        if (motionRigPath_.empty() && !motionAuthorRigPath_.empty())
            motionRigPath_ = motionAuthorRigPath_;
        if (motionDraft_.ranges.empty())
            return;
        motionRange_ = std::clamp(motionRange_, 0, static_cast<int>(motionDraft_.ranges.size()) - 1);
        const MotionDatabase::Range &range = motionDraft_.ranges[static_cast<std::size_t>(motionRange_)];
        const float length = motionRangeSeconds(range, motionDraft_.frameTime);
        if (motionPlaying_) {
            motionTime_ += deltaSeconds * motionSpeed_;
            if (length <= 0.0f) {
                motionTime_ = 0.0f;
                motionPlaying_ = false;
            } else if (motionLoop_) {
                motionTime_ = std::fmod(std::fmod(motionTime_, length) + length, length);
            } else if (motionTime_ >= length) {
                motionTime_ = length;
                motionPlaying_ = false;
            } else if (motionTime_ < 0.0f) {
                motionTime_ = 0.0f;
                motionPlaying_ = false;
            }
        }
        if (motionRigPath_.empty())
            return;
        const auto *rig = dynamic_cast<const MeshPartInstance *>(
            resolvePath(engine_.world(), motionRigPath_));
        if (rig == nullptr || !rig->skinned()) {
            motionRigPath_.clear();
            return;
        }
        applyMotionPreview();
    }

    void EditorApp::drawAnimationMotion() {
        if (session_ == nullptr) {
            ImGui::TextDisabled("Open a project to inspect motion databases.");
            return;
        }
        if (!motionOpen_) {
            ImGui::TextDisabled(
                "A .yorkmotion database holds retargeted motion-capture frames and the ranges the "
                "MotionMatcher searches. Open one, preview its ranges, and import authored clips as new ranges.");
            ImGui::Separator();
            bool any = false;
            for (const engine::AssetRecord &record : animationAssets_) {
                if (record.type != "motion")
                    continue;
                any = true;
                ImGui::PushID(record.id.c_str());
                if (ImGui::Selectable(record.source.filename().string().c_str()))
                    openMotionAsset(record.id);
                ImGui::SameLine();
                ImGui::TextDisabled("%s", record.source.generic_string().c_str());
                ImGui::PopID();
            }
            if (!any)
                ImGui::TextDisabled("No motion databases in this project. Import a .yorkmotion in Asset Manager.");
            if (!motionError_.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kError));
                ImGui::TextWrapped("%s", motionError_.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::Separator();
            ImGui::TextDisabled("Motion databases are built offline; game/projects/human/tools/build_motion_db.py "
                                "is the reference builder.");
            return;
        }
        if (motionDatabase_ == nullptr) {
            ImGui::TextColored(theme::vec4(theme::kError), "%s", motionError_.c_str());
            if (ImGui::Button("Close"))
                resetMotionEditor();
            return;
        }

        if (ImGui::Button("Save"))
            saveMotionDatabase();
        ImGui::SameLine();
        ImGui::BeginDisabled(!motionDirty_);
        if (ImGui::Button("Revert"))
            motionConfirmRevert_ = true;
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Close")) {
            if (motionDirty_)
                motionConfirmClose_ = true;
            else {
                resetMotionEditor();
                return;
            }
        }
        if (motionDirty_) {
            ImGui::SameLine();
            ImGui::TextColored(theme::vec4(theme::kWarning), "Unsaved");
        }
        if (motionConfirmClose_) {
            ImGui::TextColored(theme::vec4(theme::kWarning), "Discard the unsaved changes to this database?");
            ImGui::SameLine();
            if (ImGui::SmallButton("Discard changes")) {
                resetMotionEditor();
                return;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Keep editing"))
                motionConfirmClose_ = false;
        }
        if (motionConfirmRevert_) {
            ImGui::TextColored(theme::vec4(theme::kWarning), "Reload the database from disk and lose these edits?");
            ImGui::SameLine();
            if (ImGui::SmallButton("Reload from disk")) {
                motionConfirmRevert_ = false;
                openMotionAsset(motionAsset_);
                return;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Keep editing"))
                motionConfirmRevert_ = false;
        }
        if (!motionError_.empty())
            ImGui::TextColored(theme::vec4(theme::kError), "%s", motionError_.c_str());
        else if (!motionStatus_.empty())
            ImGui::TextDisabled("%s", motionStatus_.c_str());

        const MotionDatabase &database = *motionDatabase_;
        const float frameTime = database.frameTime();
        ImGui::Separator();
        ImGui::Text("%s", motionPath_.c_str());
        ImGui::TextDisabled("%zu joints | %zu frames @ %.1f fps (%.2f s) | %zu range(s) | %zu features | "
                            "%u trajectory point(s)",
                            database.jointCount(), database.frameCount(),
                            frameTime > 0.0f ? 1.0f / frameTime : 0.0f,
                            static_cast<double>(database.frameCount()) * frameTime,
                            database.ranges().size(), database.featureCount(),
                            database.trajectoryPoints());

        // ---- Ranges -----------------------------------------------------------
        ImGui::Separator();
        ui::sectionLabel("Ranges");
        for (std::size_t index = 0; index < motionDraft_.ranges.size(); ++index) {
            MotionDatabase::Range &range = motionDraft_.ranges[index];
            ImGui::PushID(static_cast<int>(index));
            const bool selected = motionRange_ == static_cast<int>(index);
            const std::string label = (range.name.empty() ? "Range " + std::to_string(index) : range.name) +
                                      "##motionRange";
            if (ImGui::Selectable(label.c_str(), selected)) {
                if (!selected) {
                    motionRange_ = static_cast<int>(index);
                    motionTime_ = 0.0f;
                    motionPlaying_ = false;
                }
            }
            ImGui::SameLine();
            ImGui::TextDisabled("frames %u-%u | %.2f s", range.begin, range.end,
                                static_cast<double>(motionRangeSeconds(range, frameTime)));
            if (selected) {
                ImGui::Indent();
                ImGui::TextDisabled("Name");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(200.0f);
                if (ui::inputText("##motionRangeName", range.name))
                    motionDirty_ = true;
                ImGui::SameLine();
                if (ImGui::SmallButton("Duplicate")) {
                    ImGui::Unindent();
                    ImGui::PopID();
                    duplicateMotionRange();
                    return;
                }
                ImGui::SameLine();
                ImGui::BeginDisabled(motionDraft_.ranges.size() <= 1);
                if (ImGui::SmallButton("Delete")) {
                    ImGui::EndDisabled();
                    ImGui::Unindent();
                    ImGui::PopID();
                    deleteMotionRange();
                    return;
                }
                ImGui::EndDisabled();
                if (motionDraft_.ranges.size() <= 1 && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ui::tooltip("Delete range", "A database needs at least one range.");
                ImGui::Unindent();
            }
            ImGui::PopID();
        }

        // ---- Import -----------------------------------------------------------
        ImGui::Separator();
        if (ImGui::CollapsingHeader("Import an animation as a new range")) {
            const engine::AssetRecord *chosen = nullptr;
            for (const engine::AssetRecord &record : animationAssets_) {
                if (record.id == motionImportAsset_)
                    chosen = &record;
            }
            const std::string animationLabel = chosen != nullptr
                ? chosen->source.filename().string()
                : std::string{"Choose an animation or glTF"};
            ImGui::TextDisabled("Animation");
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##motionImportAsset", animationLabel.c_str())) {
                bool any = false;
                for (const engine::AssetRecord &record : animationAssets_) {
                    if (record.type != "animation" && record.type != "gltf")
                        continue;
                    any = true;
                    ImGui::PushID(record.id.c_str());
                    if (ImGui::Selectable(record.source.filename().string().c_str(),
                                          record.id == motionImportAsset_)) {
                        motionImportAsset_ = record.id;
                        motionImportClip_ = 0;
                        motionImportName_ = record.source.stem().string();
                    }
                    ImGui::PopID();
                }
                if (!any)
                    ImGui::TextDisabled("No .yorkanim or glTF assets imported yet.");
                ImGui::EndCombo();
            }
            if (chosen != nullptr && chosen->type == "gltf") {
                const std::vector<std::string> names = engine_.animationClipNames(chosen->id);
                if (names.empty()) {
                    ImGui::TextDisabled("This glTF has no animation clips.");
                } else {
                    motionImportClip_ = std::clamp(motionImportClip_, 0,
                                                   static_cast<int>(names.size()) - 1);
                    ImGui::TextDisabled("Clip");
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    if (ImGui::BeginCombo("##motionImportClip", names[static_cast<std::size_t>(motionImportClip_)].c_str())) {
                        for (std::size_t i = 0; i < names.size(); ++i) {
                            ImGui::PushID(static_cast<int>(i));
                            if (ImGui::Selectable(names[i].c_str(), static_cast<int>(i) == motionImportClip_)) {
                                motionImportClip_ = static_cast<int>(i);
                                motionImportName_ = names[i];
                            }
                            ImGui::PopID();
                        }
                        ImGui::EndCombo();
                    }
                }
            }
            ImGui::TextDisabled("Range name");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(220.0f);
            ui::inputText("##motionImportName", motionImportName_);
            ImGui::SameLine();
            ImGui::BeginDisabled(chosen == nullptr);
            const bool import = ImGui::Button("Import");
            ImGui::EndDisabled();
            if (import) {
                // The import replaces the draft and reconstruction; return
                // before the preview code below reads the old references.
                importMotionClip();
                return;
            }
            ImGui::TextDisabled("The clip is resampled to %.1f fps and its root motion, contacts and features are "
                                "recomputed from the preview rig.", frameTime > 0.0f ? 1.0f / frameTime : 0.0f);
        }

        // ---- Preview ----------------------------------------------------------
        ImGui::Separator();
        ui::sectionLabel("Preview");
        if (motionDraft_.ranges.empty()) {
            ImGui::TextDisabled("This database has no ranges.");
        } else {
            motionRange_ = std::clamp(motionRange_, 0, static_cast<int>(motionDraft_.ranges.size()) - 1);
            const MotionDatabase::Range &range = motionDraft_.ranges[static_cast<std::size_t>(motionRange_)];
            const float length = motionRangeSeconds(range, frameTime);
            if (length > 0.0f) {
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::SliderFloat("##motionTime", &motionTime_, 0.0f, length, "%.3f s"))
                    motionPlaying_ = false;
                motionTime_ = std::clamp(motionTime_, 0.0f, length);
            } else {
                motionTime_ = 0.0f;
                ImGui::TextDisabled("Single-frame range");
            }
            if (ImGui::Button(motionPlaying_ ? "Pause" : "Play"))
                motionPlaying_ = !motionPlaying_;
            ImGui::SameLine();
            if (ImGui::Button("Restart")) {
                motionTime_ = 0.0f;
                motionPlaying_ = length > 0.0f;
            }
            ImGui::SameLine();
            ImGui::Checkbox("Loop", &motionLoop_);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90.0f);
            ImGui::DragFloat("Speed", &motionSpeed_, 0.01f, -3.0f, 3.0f, "%.2fx");

            const auto frameIndex = range.begin + static_cast<uint32_t>(std::floor(
                frameTime > 0.0f ? std::clamp(motionTime_ / frameTime, 0.0f,
                                              static_cast<float>(range.end - range.begin - 1)) : 0.0f));
            const std::uint8_t contacts = database.contacts(frameIndex);
            ImGui::TextDisabled("Frame %u of %u | %s | root %.2f m/s, yaw %.2f rad/s", frameIndex, range.end - 1,
                                contacts == 0 ? "no contact" : contacts == 3 ? "both feet"
                                    : contacts == 1 ? "left foot" : "right foot",
                                static_cast<double>(glm::length(database.rootVelocity(frameIndex))),
                                static_cast<double>(database.rootYawRate(frameIndex)));
        }

        // Preview rig selection, matching the Animation panel's behaviour.
        struct RigMatch {
            MeshPartInstance *rig{};
            std::size_t matched{};
        };
        std::vector<RigMatch> rigs;
        for (Instance *instance : engine_.world().descendants()) {
            auto *part = dynamic_cast<MeshPartInstance *>(instance);
            if (part == nullptr || !part->skinned())
                continue;
            rigs.push_back({part, matchedJoints(database, *part)});
        }
        std::sort(rigs.begin(), rigs.end(), [](const RigMatch &a, const RigMatch &b) {
            if (a.matched != b.matched)
                return a.matched > b.matched;
            return a.rig->name() < b.rig->name();
        });
        MeshPartInstance *activeRig = motionRigPath_.empty() ? nullptr
            : dynamic_cast<MeshPartInstance *>(resolvePath(engine_.world(), motionRigPath_));
        ImGui::TextDisabled("Rig");
        ImGui::SameLine();
        if (rigs.empty()) {
            ImGui::TextDisabled("No skinned MeshParts in this scene. Place the model first.");
        } else {
            const std::string label = activeRig != nullptr ? fullName(*activeRig) : std::string{"Choose a rig"};
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::BeginCombo("##motionRig", label.c_str())) {
                for (const RigMatch &match : rigs) {
                    ImGui::PushID(match.rig);
                    if (ImGui::Selectable(fullName(*match.rig).c_str(), match.rig == activeRig)) {
                        stopMotionPreview();
                        motionAuthorRigPath_ = pathOf(*match.rig);
                        motionRigPath_ = motionAuthorRigPath_;
                        session_->select(match.rig);
                    }
                    ImGui::SameLine();
                    ImGui::TextDisabled("%zu/%zu joints", match.matched, database.jointCount());
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
        }
        if (session_->mode() != PlayMode::Edit)
            ImGui::TextDisabled("Preview is available in Edit mode. Play and Run use the game's matchers.");
        else if (activeRig != nullptr) {
            ImGui::TextDisabled("Previewing on %s; joints return to rest when you stop.", fullName(*activeRig).c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Stop preview"))
                stopMotionPreview();
        }

        if (ImGui::TreeNode("Joints and features")) {
            ImGui::TextDisabled("Feature layout: %u foot positions, %u foot velocities, 3 hips velocity, "
                                "%u trajectory samples",
                                6u, 6u, database.trajectoryPoints());
            for (std::size_t joint = 0; joint < database.jointCount(); ++joint) {
                const bool mapped = activeRig != nullptr && activeRig->skinned() &&
                                    activeRig->skin()->skeleton->findJoint(database.jointNames()[joint]).has_value();
                ImGui::BulletText("%s%s", database.jointNames()[joint].c_str(), mapped ? "" : "  (not on rig)");
            }
            ImGui::TextDisabled("Trajectory times:");
            for (const float time : database.trajectoryTimes())
                ImGui::SameLine(), ImGui::Text(" %.2fs", static_cast<double>(time));
            ImGui::TreePop();
        }
    }
}
