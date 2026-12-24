#include "editor/editor_app.hxx"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <unordered_map>

#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "assets/gltf_importer.hxx"
#include "assets/image_decode.hxx"
#include "assets/obj_importer.hxx"

#include "engine/core/world/world.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/animation/motion_database.hxx"
#include "engine/animation/skeleton.hxx"
#include "engine/audio/audio_assets.hxx"
#include "engine/audio/audio_decode.hxx"
#include "engine/audio/audio_service.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/scene/scene_document.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/effect_instances.hxx"
#include "engine/ui/gui_object.hxx"
#include "ui/theme.hxx"
#include "ui/widgets.hxx"

namespace york::editor {
    namespace fs = std::filesystem;
    using engine::Instance;
    using engine::reflection::PropertyInfo;
    using engine::reflection::PropertyType;
    using engine::reflection::PropertyValue;
    using engine::reflection::Registry;
    using ui::Icon;
    namespace theme = ui::theme;

    namespace {
        constexpr const char *kInstancePayload = "YORK_INSTANCE";
        constexpr const char *kAssetPayload = "YORK_ASSET";

        [[nodiscard]] Icon iconFor(const std::string_view className) {
            if (className == "World") return Icon::World;
            if (className == "Part") return Icon::Part;
            if (className == "MeshPart") return Icon::MeshPart;
            if (className == "Camera") return Icon::Camera;
            if (className == "Light") return Icon::Light;
            if (className == "Attachment") return Icon::Attachment;
            if (className.ends_with("Constraint")) return Icon::Constraint;
            if (className == "Observer") return Icon::Service;
            if (className == "Fluid" || className == "FluidMaterial") return Icon::Droplet;
            return Icon::Folder;
        }

        [[nodiscard]] Icon iconForAsset(const std::string_view type) {
            if (type == "image") return Icon::Image;
            if (type == "gltf" || type == "obj") return Icon::MeshPart;
            if (type == "animation") return Icon::Play;
            if (type == "motion") return Icon::Run;
            return Icon::File;
        }

        [[nodiscard]] bool subtreeMatches(const Instance &instance, const std::string &filter) {
            if (ui::matchesFilter(instance.name(), filter))
                return true;
            for (const Instance *child : instance.children())
                if (subtreeMatches(*child, filter))
                    return true;
            return false;
        }

        // A wireframe thumbnail. With a clip and time, every skin's joints are
        // posed by the clip's channels where names match, so an imported
        // animation can be inspected before it is placed in the scene.
        void drawModelPreview(const types::VisualAssetBundle &model, float &yaw, float &pitch, const bool showRig,
                              const engine::AnimationClip *clip = nullptr, const float time = 0.0f) {
            const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
            const ImVec2 size{width, std::clamp(width * 0.75f, 150.0f, 320.0f)};
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton("##modelPreview", size);
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                yaw += ImGui::GetIO().MouseDelta.x * 0.01f;
                pitch = std::clamp(pitch + ImGui::GetIO().MouseDelta.y * 0.01f, -1.4f, 1.4f);
            }
            ImDrawList *list = ImGui::GetWindowDrawList();
            list->AddRectFilled(origin, {origin.x + size.x, origin.y + size.y}, theme::u32(theme::kGunmetal0));
            list->PushClipRect(origin, {origin.x + size.x, origin.y + size.y}, true);
            const glm::mat4 rotation = glm::rotate(glm::mat4{1.0f}, pitch, glm::vec3{1, 0, 0}) *
                                       glm::rotate(glm::mat4{1.0f}, yaw, glm::vec3{0, 1, 0});
            std::vector<std::pair<glm::vec3, glm::vec3>> edges;
            edges.reserve(18000);
            glm::vec2 low{std::numeric_limits<float>::max()}, high{-std::numeric_limits<float>::max()};
            const auto add = [&](glm::vec3 a, glm::vec3 b) {
                if (edges.size() >= 18000) return;
                a = glm::vec3{rotation * glm::vec4{a, 1}};
                b = glm::vec3{rotation * glm::vec4{b, 1}};
                if (glm::any(glm::isnan(a)) || glm::any(glm::isinf(a)) ||
                    glm::any(glm::isnan(b)) || glm::any(glm::isinf(b))) return;
                low = glm::min(low, glm::min(glm::vec2{a}, glm::vec2{b}));
                high = glm::max(high, glm::max(glm::vec2{a}, glm::vec2{b}));
                edges.emplace_back(a, b);
            };
            std::vector<std::vector<glm::mat4>> jointMatrices(model.skins.size());
            std::vector<std::vector<glm::mat4>> skinMatrices(model.skins.size());
            for (std::size_t i = 0; i < model.skins.size(); ++i) {
                try {
                    const engine::Skeleton skeleton{model.skins[i]};
                    std::vector<engine::JointTransform> pose = skeleton.restPose();
                    if (clip != nullptr) {
                        for (const engine::AnimationClip::Target &target : clip->targets()) {
                            const auto joint = skeleton.findJoint(target.name);
                            if (!joint)
                                continue;
                            engine::JointTransform &local = pose[*joint];
                            if (target.translation) {
                                const glm::vec4 value = clip->sample(*target.translation, time);
                                local.translation = {value.x, value.y, value.z};
                            }
                            if (target.rotation)
                                local.rotation = engine::quatFromXyzw(clip->sample(*target.rotation, time));
                            if (target.scale) {
                                const glm::vec4 value = clip->sample(*target.scale, time);
                                local.scale = {value.x, value.y, value.z};
                            }
                        }
                    }
                    jointMatrices[i].resize(skeleton.jointCount());
                    skinMatrices[i].resize(skeleton.jointCount());
                    skeleton.modelMatrices(pose, jointMatrices[i]);
                    skeleton.skinMatrices(jointMatrices[i], skinMatrices[i]);
                } catch (const std::invalid_argument &) {
                    jointMatrices[i].clear();
                    skinMatrices[i].clear();
                }
            }
            for (const auto &object : model.objects) {
                if (object.meshIndex >= model.meshes.size()) continue;
                const auto &mesh = model.meshes[object.meshIndex];
                const bool hasSkin = object.skinIndex && *object.skinIndex < model.skins.size() &&
                    !skinMatrices[*object.skinIndex].empty() && mesh.skin.size() == mesh.vertices.size();
                const std::size_t triangles = mesh.indices.size() / 3;
                const std::size_t stride = std::max<std::size_t>(1, (triangles + 2999) / 3000);
                for (std::size_t t = 0; t < triangles && edges.size() < 9000; t += stride) {
                    const auto a = mesh.indices[t * 3], b = mesh.indices[t * 3 + 1], c = mesh.indices[t * 3 + 2];
                    if (a >= mesh.vertices.size() || b >= mesh.vertices.size() || c >= mesh.vertices.size()) continue;
                    const auto point = [&](const std::uint32_t i) {
                        if (hasSkin) {
                            const auto &influence = mesh.skin[i];
                            const auto &matrices = skinMatrices[*object.skinIndex];
                            glm::mat4 blended{0.0f};
                            float total = 0.0f;
                            for (int slot = 0; slot < 4; ++slot) {
                                const float weight = influence.weights[slot];
                                const std::size_t joint = influence.joints[slot];
                                if (weight <= 0.0f || joint >= matrices.size()) continue;
                                blended += matrices[joint] * weight;
                                total += weight;
                            }
                            if (total > 1.0e-6f) {
                                if (total < 0.999f || total > 1.001f) blended /= total;
                                return glm::vec3{blended * glm::vec4{mesh.vertices[i].position, 1}};
                            }
                            return mesh.vertices[i].position;
                        }
                        return glm::vec3{object.worldTransform * glm::vec4{mesh.vertices[i].position, 1}};
                    };
                    const glm::vec3 p = point(a), q = point(b), r = point(c);
                    add(p, q); add(q, r); add(r, p);
                }
            }
            const std::size_t meshEdges = edges.size();
            if (showRig) for (std::size_t skinIndex = 0; skinIndex < model.skins.size(); ++skinIndex) {
                const auto &skin = model.skins[skinIndex];
                const auto &transforms = jointMatrices[skinIndex];
                for (std::size_t i = 0; i < transforms.size(); ++i)
                    if (skin.joints[i].parent)
                        add(glm::vec3{transforms[i][3]}, glm::vec3{transforms[*skin.joints[i].parent][3]});
            }
            if (!edges.empty()) {
                const glm::vec2 center = (low + high) * 0.5f;
                const glm::vec2 extent = glm::max(high - low, glm::vec2{1.0e-4f});
                const float scale = 0.85f * std::min(size.x / extent.x, size.y / extent.y);
                const auto screen = [&](const glm::vec3 p) {
                    return ImVec2{origin.x + size.x * 0.5f + (p.x - center.x) * scale,
                                  origin.y + size.y * 0.5f - (p.y - center.y) * scale};
                };
                for (std::size_t i = 0; i < edges.size(); ++i)
                    list->AddLine(screen(edges[i].first), screen(edges[i].second),
                                  theme::u32(i < meshEdges ? theme::kCeramicDim : theme::kAccent), i < meshEdges ? 1.0f : 2.0f);
            }
            list->PopClipRect();
        }

        [[nodiscard]] std::string fullName(const Instance &instance) {
            std::string name = instance.name();
            for (const Instance *parent = instance.parent(); parent != nullptr && parent->parent() != nullptr;
                 parent = parent->parent())
                name = parent->name() + "." + name;
            return name;
        }
    }

    // ---- Insert menu (shared by Scene menu and Explorer context menu) ------------

    void EditorApp::insertMenu(Instance *parent) {
        std::map<std::string_view, std::vector<const engine::reflection::ClassInfo *>> byCategory;
        for (const auto *info : Registry::instance().creatableClasses())
            byCategory[info->insertCategory].push_back(info);
        for (const auto &[category, classes] : byCategory) {
            if (!ImGui::BeginMenu(std::string{category}.c_str()))
                continue;
            for (const auto *info : classes) {
                const std::string label = info->name == "Instance" ? "Folder" : std::string{info->name};
                if (ImGui::MenuItem(label.c_str()))
                    session_->insert(info->name, parent);
            }
            ImGui::EndMenu();
        }
    }

    // ---- Explorer (D15: game tree + Scripts service) -------------------------------

    void EditorApp::drawExplorer() {
        Panel &state = panel("explorer");
        if (!state.visible)
            return;
        if (!ImGui::Begin("Explorer", &state.visible)) {
            ImGui::End();
            return;
        }
        ui::filterField("##explorerFilter", explorerFilter_, "Filter workspace");
        ImGui::BeginChild("##tree");

        engine::World &world = engine_.world();
        Instance *dropTarget = nullptr;
        std::optional<std::size_t> dropIndex;
        Instance *contextTarget = nullptr;

        std::function<void(Instance &, bool)> drawNode = [&](Instance &instance, const bool isRoot) {
            if (!explorerFilter_.empty() && !isRoot && !subtreeMatches(instance, explorerFilter_))
                return;
            const std::string_view className = Registry::instance().className(instance);
            const auto children = instance.children();
            ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth |
                                       ImGuiTreeNodeFlags_OpenOnDoubleClick;
            if (children.empty()) flags |= ImGuiTreeNodeFlags_Leaf;
            if (isRoot || !explorerFilter_.empty()) flags |= ImGuiTreeNodeFlags_DefaultOpen;
            if (session_->isSelected(instance)) flags |= ImGuiTreeNodeFlags_Selected;

            ImGui::PushID(&instance);
            const bool engineOwned = engine_.isEngineOwned(instance);
            const bool renamingThis = renaming_ == &instance;
            const bool open = ImGui::TreeNodeEx("##node", flags, "%s", "");
            // Clicks select; arrows open (Studio behaviour).
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen())
                session_->select(isRoot ? nullptr : &instance, ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper);
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !isRoot && !engineOwned) {
                renaming_ = &instance;
                renameTarget_ = instance.name();
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                if (!isRoot && !session_->isSelected(instance))
                    session_->select(&instance);
                contextTarget = &instance;
            }
            // Drag to reparent (D13).
            if (!isRoot && !engineOwned && ImGui::BeginDragDropSource()) {
                if (!session_->isSelected(instance))
                    session_->select(&instance);
                Instance *payload = &instance;
                ImGui::SetDragDropPayload(kInstancePayload, &payload, sizeof(payload));
                ImGui::Text("Move %s", session_->selection().size() > 1
                    ? (std::to_string(session_->selection().size()) + " items").c_str() : instance.name().c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (ImGui::AcceptDragDropPayload(kInstancePayload))
                    dropTarget = &instance;
                ImGui::EndDragDropTarget();
            }

            // Label drawn over the tree node: icon, name (or rename field), class.
            ImGui::SameLine(0.0f, 0.0f);
            ui::icon(iconFor(className), isRoot ? theme::kAccent : engineOwned ? theme::kCeramicFaint : theme::kCeramicDim);
            ImGui::SameLine();
            if (renamingThis) {
                if (ImGui::IsWindowAppearing() || !ImGui::IsAnyItemActive())
                    ImGui::SetKeyboardFocusHere();
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ui::inputText("##rename", renameTarget_, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
                    session_->rename(instance, renameTarget_);
                    renaming_ = nullptr;
                } else if (ImGui::IsItemDeactivated() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                    renaming_ = nullptr;
                }
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(engineOwned ? theme::kCeramicDim : theme::kCeramic));
                ImGui::TextUnformatted(instance.name().empty() ? "(unnamed)" : instance.name().c_str());
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::TextUnformatted(std::string{className}.c_str());
                ImGui::PopStyleColor();
            }
            if (open) {
                for (Instance *child : children)
                    drawNode(*child, false);
                ImGui::TreePop();
            }
            ImGui::PopID();
        };
        drawNode(world, true);

        // The Scripts service (D15): virtually parented to nil, flat list of
        // the project's .luau files.
        ImGui::PushID("Scripts");
        const bool scriptsOpen = ImGui::TreeNodeEx("##scripts", ImGuiTreeNodeFlags_SpanAvailWidth |
                                                   ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow, "%s", "");
        if (ImGui::BeginPopupContextItem("##scriptsContext")) {
            commands_.menuItem("script.new");
            ImGui::EndPopup();
        }
        ImGui::SameLine(0.0f, 0.0f);
        ui::icon(Icon::Service, theme::kAccent);
        ImGui::SameLine();
        ImGui::TextUnformatted("Scripts");
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
        ImGui::TextUnformatted("Service");
        ImGui::PopStyleColor();
        if (scriptsOpen) {
            std::optional<fs::path> toDelete;
            for (const fs::path &file : session_->scriptFiles()) {
                const std::string name = session_->sourceName(file);
                if (!ui::matchesFilter(name, explorerFilter_))
                    continue;
                ImGui::PushID(name.c_str());
                ImGui::TreeNodeEx("##script", ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_SpanAvailWidth |
                                  ImGuiTreeNodeFlags_NoTreePushOnOpen, "%s", "");
                if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                    session_->openScript(file);
                if (ImGui::BeginPopupContextItem("##scriptContext")) {
                    if (ImGui::MenuItem("Open")) session_->openScript(file);
                    if (ImGui::MenuItem("Rename")) {
                        renamingScript_ = file;
                        renameTarget_ = name;
                    }
                    if (ImGui::MenuItem("Delete")) toDelete = file;
                    ImGui::Separator();
                    if (ImGui::MenuItem("Luau API reference")) {
                        showDocumentation();
                        documentationState_.openOverview();
                    }
                    ImGui::EndPopup();
                }
                ImGui::SameLine(0.0f, 0.0f);
                ui::icon(Icon::Script, theme::kCeramicDim);
                ImGui::SameLine();
                if (renamingScript_ == file) {
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    if (!ImGui::IsAnyItemActive()) ImGui::SetKeyboardFocusHere();
                    if (ui::inputText("##renameScript", renameTarget_, ImGuiInputTextFlags_EnterReturnsTrue)) {
                        session_->renameScript(file, renameTarget_);
                        renamingScript_.clear();
                    } else if (ImGui::IsItemDeactivated()) {
                        renamingScript_.clear();
                    }
                } else {
                    ImGui::TextUnformatted(name.c_str());
                }
                ImGui::PopID();
            }
            if (toDelete)
                session_->deleteScript(*toDelete);
            ImGui::TreePop();
        }
        ImGui::PopID();

        // Empty space below the tree: drop onto the World root.
        ImGui::Dummy(ImGui::GetContentRegionAvail());
        if (ImGui::BeginDragDropTarget()) {
            if (ImGui::AcceptDragDropPayload(kInstancePayload))
                dropTarget = &world;
            ImGui::EndDragDropTarget();
        }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
            session_->clearSelection();
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
            contextTarget = &world;
        ImGui::EndChild();

        if (dropTarget != nullptr)
            session_->reparent(session_->selection(), *dropTarget, dropIndex);
        if (contextTarget != nullptr)
            ImGui::OpenPopup("##explorerContext");
        if (ImGui::BeginPopup("##explorerContext")) {
            if (ImGui::BeginMenu("Insert Object")) {
                Instance *parent = session_->primarySelection();
                insertMenu(parent != nullptr ? parent : &world);
                ImGui::EndMenu();
            }
            ImGui::Separator();
            commands_.menuItem("edit.rename");
            commands_.menuItem("edit.duplicate");
            commands_.menuItem("edit.copy");
            commands_.menuItem("edit.paste");
            commands_.menuItem("edit.delete");
            ImGui::Separator();
            commands_.menuItem("edit.group");
            commands_.menuItem("edit.ungroup");
            ImGui::Separator();
            if (ImGui::MenuItem("Documentation") && contextTarget != nullptr)
                openDocumentationClass(std::string{Registry::instance().className(*contextTarget)});
            ImGui::EndPopup();
        }
        ImGui::End();
    }

    // ---- Properties ------------------------------------------------------------------

    void EditorApp::drawProperties() {
        Panel &state = panel("properties");
        if (!state.visible)
            return;
        if (!ImGui::Begin("Properties", &state.visible)) {
            ImGui::End();
            return;
        }
        ui::filterField("##propertyFilter", propertyFilter_, "Filter properties");
        Instance *primary = session_->primarySelection();
        if (primary == nullptr) {
            ImGui::TextDisabled("Select an Instance to see its properties.");
            ImGui::End();
            return;
        }
        const std::string_view className = Registry::instance().className(*primary);
        ui::icon(iconFor(className), theme::kAccent);
        ImGui::SameLine();
        ImGui::Text("%s", std::string{className}.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Docs"))
            openDocumentationClass(std::string{className});
        if (ImGui::IsItemHovered())
            ui::tooltip("Documentation", "Open the Luau reference for this class.", "F1");
        if (session_->selection().size() > 1) {
            ImGui::SameLine();
            ImGui::TextDisabled("(%zu selected; edits apply to all)", session_->selection().size());
        }

        const auto context = session_->propertyContext();
        std::map<std::string_view, std::vector<const PropertyInfo *>> byCategory;
        std::vector<std::string_view> categoryOrder;
        for (const PropertyInfo *info : Registry::instance().propertiesOf(*primary)) {
            if (const auto *object = dynamic_cast<const engine::GuiObject *>(primary)) {
                if ((info->name == "Text" || info->name == "Font" || info->name == "TextSize" ||
                     info->name == "TextColor3" || info->name == "TextTransparency") && !object->hasText())
                    continue;
                if ((info->name == "Image" || info->name == "ImageColor3" || info->name == "ImageTransparency") &&
                    !object->hasImage())
                    continue;
            }
            if (!ui::matchesFilter(info->name, propertyFilter_))
                continue;
            if (!byCategory.contains(info->category))
                categoryOrder.push_back(info->category);
            byCategory[info->category].push_back(info);
        }

        // Applies to every selected Instance that has the property. A drag
        // or edit session is one undo step (begin on activate, commit on
        // release).
        const auto edit = [&](const PropertyInfo &info, const PropertyValue &value, const bool activated,
                              const bool finished) {
            if (activated)
                session_->beginTransform();
            for (Instance *instance : session_->selection())
                if (Registry::instance().property(*instance, info.name) == &info)
                    session_->applyLive(*instance, info.name, value);
            if (finished)
                session_->commitTransform("Set " + std::string{info.name});
        };

        for (const std::string_view category : categoryOrder) {
            if (!ImGui::CollapsingHeader(std::string{category}.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
                continue;
            if (!ImGui::BeginTable(std::string{category}.c_str(), 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_Resizable))
                continue;
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.42f);
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.58f);
            for (const PropertyInfo *info : byCategory[category]) {
                const auto current = info->get(*primary, context);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
                ImGui::TextUnformatted(std::string{info->name}.c_str());
                ImGui::PopStyleColor();
                if (!info->serialized && ImGui::IsItemHovered())
                    ui::tooltip(info->name, "Live simulation state. Not saved with the scene.");
                ImGui::TableNextColumn();
                ImGui::PushID(info);
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (!current) {
                    ImGui::TextDisabled("Available while simulating");
                    ImGui::PopID();
                    continue;
                }
                const bool readOnly = info->readOnly();
                ImGui::BeginDisabled(readOnly);
                const std::string unit = info->unit.empty() ? std::string{} : " " + std::string{info->unit};
                switch (info->type) {
                    case PropertyType::Bool: {
                        bool value = std::get<bool>(*current);
                        if (ImGui::Checkbox("##v", &value))
                            edit(*info, value, true, true);
                        break;
                    }
                    case PropertyType::Number:
                    case PropertyType::Angle: {
                        double value = std::get<double>(*current);
                        if (std::isinf(value)) {
                            ImGui::TextUnformatted(value > 0 ? "\xE2\x88\x9E (no limit)" : "-\xE2\x88\x9E");
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Set"))
                                edit(*info, 1000.0, true, true);
                            break;
                        }
                        const std::string format = "%.3f" + unit;
                        const bool changed = ImGui::DragScalar("##v", ImGuiDataType_Double, &value,
                                                               static_cast<float>(info->dragSpeed), &info->minimum,
                                                               &info->maximum, format.c_str());
                        const bool activated = ImGui::IsItemActivated();
                        if (activated || changed)
                            edit(*info, value, activated, false);
                        if (ImGui::IsItemDeactivatedAfterEdit())
                            edit(*info, value, false, true);
                        break;
                    }
                    case PropertyType::String: {
                        std::string value = std::get<std::string>(*current);
                        if (info->name == "Font" && dynamic_cast<engine::GuiObject *>(primary)) {
                            if (ImGui::BeginCombo("##v", value.c_str())) {
                                if (ImGui::Selectable("Default", value == "Default"))
                                    edit(*info, std::string{"Default"}, true, true);
                                try {
                                    for (const auto &asset : session_->assets().scan()) {
                                        if (asset.type != "font") continue;
                                        ImGui::PushID(asset.id.c_str());
                                        if (ImGui::Selectable(asset.source.filename().string().c_str(), value == asset.id))
                                            edit(*info, asset.id, true, true);
                                        ImGui::PopID();
                                    }
                                } catch (const std::exception &error) {
                                    ImGui::TextWrapped("Cannot list fonts: %s", error.what());
                                }
                                ImGui::EndCombo();
                            }
                            if (ImGui::IsItemHovered())
                                ImGui::SetTooltip("Import a TTF or OTF font in Asset Manager to use it here.");
                        } else if (info->name == "Text" && dynamic_cast<engine::GuiObject *>(primary)) {
                            const bool changed = ui::inputText("##v", value);
                            const bool activated = ImGui::IsItemActivated();
                            if (activated || changed)
                                edit(*info, value, activated, false);
                            if (ImGui::IsItemDeactivatedAfterEdit())
                                session_->commitTransform("Set " + std::string{info->name});
                        } else {
                            ui::inputText("##v", value);
                            if (ImGui::IsItemDeactivatedAfterEdit())
                                edit(*info, value, true, true);
                        }
                        break;
                    }
                    case PropertyType::Vector2:
                    case PropertyType::UDim: {
                        glm::vec2 value = std::get<glm::vec2>(*current);
                        const bool changed = ImGui::DragFloat2("##v", &value.x, static_cast<float>(info->dragSpeed),
                                                               static_cast<float>(info->minimum),
                                                               static_cast<float>(info->maximum), "%.3f");
                        const bool activated = ImGui::IsItemActivated();
                        if (activated || changed)
                            edit(*info, value, activated, false);
                        if (ImGui::IsItemDeactivatedAfterEdit())
                            edit(*info, value, false, true);
                        if (info->type == PropertyType::UDim && ImGui::IsItemHovered())
                            ImGui::SetTooltip("Scale, offset");
                        break;
                    }
                    case PropertyType::Vector4:
                    case PropertyType::UDim2: {
                        glm::vec4 value = std::get<glm::vec4>(*current);
                        const bool changed = ImGui::DragFloat4("##v", &value.x, static_cast<float>(info->dragSpeed),
                                                               static_cast<float>(info->minimum),
                                                               static_cast<float>(info->maximum), "%.3f");
                        const bool activated = ImGui::IsItemActivated();
                        if (activated || changed)
                            edit(*info, value, activated, false);
                        if (ImGui::IsItemDeactivatedAfterEdit())
                            edit(*info, value, false, true);
                        if (info->type == PropertyType::UDim2 && ImGui::IsItemHovered())
                            ImGui::SetTooltip("X scale, X offset, Y scale, Y offset");
                        break;
                    }
                    case PropertyType::Vector3: {
                        glm::vec3 value = std::get<glm::vec3>(*current);
                        const std::string format = "%.3f" + unit;
                        const bool changed = ImGui::DragFloat3("##v", &value.x, static_cast<float>(info->dragSpeed),
                                                               static_cast<float>(info->minimum),
                                                               static_cast<float>(info->maximum), format.c_str());
                        const bool activated = ImGui::IsItemActivated();
                        if (activated || changed)
                            edit(*info, value, activated, false);
                        if (ImGui::IsItemDeactivatedAfterEdit())
                            edit(*info, value, false, true);
                        break;
                    }
                    case PropertyType::Color: {
                        glm::vec3 value = std::get<glm::vec3>(*current);
                        const bool changed = ImGui::ColorEdit3("##v", &value.x, ImGuiColorEditFlags_DisplayRGB);
                        const bool activated = ImGui::IsItemActivated();
                        if (activated || changed)
                            edit(*info, value, activated, false);
                        if (ImGui::IsItemDeactivatedAfterEdit())
                            edit(*info, value, false, true);
                        break;
                    }
                    case PropertyType::Rotation: {
                        // Shown as XYZ Euler degrees, stored as a quaternion.
                        const glm::quat rotation = std::get<glm::quat>(*current);
                        glm::vec3 euler = glm::degrees(glm::eulerAngles(rotation));
                        const bool changed = ImGui::DragFloat3("##v", &euler.x, 0.5f, -360.0f, 360.0f, "%.1f°");
                        const bool activated = ImGui::IsItemActivated();
                        const PropertyValue value = glm::quat{glm::radians(euler)};
                        if (activated || changed)
                            edit(*info, value, activated, false);
                        if (ImGui::IsItemDeactivatedAfterEdit())
                            edit(*info, value, false, true);
                        break;
                    }
                    case PropertyType::Enum: {
                        const std::string value = std::get<std::string>(*current);
                        if (ImGui::BeginCombo("##v", value.c_str())) {
                            for (const std::string_view option : info->enumOptions)
                                if (ImGui::Selectable(std::string{option}.c_str(), option == value))
                                    edit(*info, std::string{option}, true, true);
                            ImGui::EndCombo();
                        }
                        break;
                    }
                    case PropertyType::InstanceRef: {
                        Instance *target = std::get<Instance *>(*current);
                        const std::string preview = target != nullptr ? fullName(*target) : std::string{"None"};
                        if (ImGui::BeginCombo("##v", preview.c_str())) {
                            if (ImGui::Selectable("None", target == nullptr))
                                edit(*info, static_cast<Instance *>(nullptr), true, true);
                            for (Instance *candidate : engine_.world().descendants()) {
                                if (Registry::instance().className(*candidate) != info->referenceClass)
                                    continue;
                                ImGui::PushID(candidate);
                                if (ImGui::Selectable(fullName(*candidate).c_str(), candidate == target))
                                    edit(*info, candidate, true, true);
                                ImGui::PopID();
                            }
                            ImGui::EndCombo();
                        }
                        break;
                    }
                }
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::End();
    }

    // ---- World tools ---------------------------------------------------------------

    void EditorApp::drawWorldTools() {
        Panel &state = panel("world");
        if (!state.visible) return;
        if (!ImGui::Begin("World Tools", &state.visible)) {
            ImGui::End();
            return;
        }
        ImGui::TextWrapped("Select an object to edit its properties. Changes render in the viewport.");
        if (ImGui::SmallButton("Terrain and effects guide"))
            openDocumentationTopic("landscape");
        ImGui::SameLine();
        if (ImGui::SmallButton("Rendering guide"))
            openDocumentationTopic("rendering");
        if (ImGui::CollapsingHeader("Terrain sculpt", ImGuiTreeNodeFlags_DefaultOpen)) {
            auto *terrain = dynamic_cast<engine::TerrainInstance *>(session_->primarySelection());
            ImGui::BeginDisabled(session_->mode() != PlayMode::Edit || !terrain);
            ImGui::Checkbox("Sculpt terrain", &sculptEnabled_);
            if (ImGui::RadioButton("Raise", !sculptLower_)) sculptLower_ = false;
            ImGui::SameLine();
            if (ImGui::RadioButton("Lower", sculptLower_)) sculptLower_ = true;
            const float maxRadius = terrain ? terrain->size() : 65536.0f;
            ImGui::DragFloat("Brush radius", &sculptRadius_, 0.5f, 0.1f, maxRadius, "%.1f m");
            ImGui::DragFloat("Brush strength", &sculptStrength_, 0.1f, 0.1f, 1000.0f, "%.1f m/s");
            ImGui::TextDisabled("Drag on terrain; hold Shift to invert.");
            if (ImGui::Button("Clear sculpt edits") && terrain) {
                session_->beginTransform();
                terrain->clearSculpt();
                session_->commitTransform("Clear terrain sculpt");
            }
            ImGui::EndDisabled();
            if (!terrain) ImGui::TextDisabled("Select a Terrain to sculpt.");
        }
        ImGui::TextDisabled("Atmosphere and clouds require a Sky. The first enabled effect of each type is used.");
        const auto group = [&](const char *title, std::initializer_list<const char *> classes) {
            if (!ImGui::CollapsingHeader(title, ImGuiTreeNodeFlags_DefaultOpen)) return;
            for (const char *name : classes) {
                ImGui::PushID(name);
                std::vector<Instance *> found;
                for (Instance *instance : engine_.world().descendants())
                    if (Registry::instance().className(*instance) == name)
                        found.push_back(instance);
                ImGui::TextUnformatted(name);
                ImGui::SameLine();
                if (found.empty()) {
                    Instance *parent = &engine_.world();
                    const bool vegetation = std::string_view{name} == "Forest" || std::string_view{name} == "Grass";
                    if (vegetation) {
                        parent = nullptr;
                        for (Instance *instance : engine_.world().descendants())
                            if (dynamic_cast<engine::TerrainInstance *>(instance)) { parent = instance; break; }
                    }
                    ImGui::BeginDisabled(session_->mode() != PlayMode::Edit || parent == nullptr);
                    if (ImGui::SmallButton("Add")) session_->insert(name, parent);
                    ImGui::EndDisabled();
                    if (vegetation && !parent && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        ImGui::SetTooltip("Add a Terrain first.");
                } else {
                    Instance *target = found.front();
                    for (Instance *candidate : found)
                        if (auto *effect = dynamic_cast<engine::PostEffectInstance *>(candidate); effect && effect->enabled()) {
                            target = candidate;
                            break;
                        }
                    if (ImGui::SmallButton("Edit")) {
                        session_->select(target);
                        panel("properties").visible = true;
                        ImGui::SetWindowFocus("Properties");
                    }
                    if (auto *terrain = dynamic_cast<engine::TerrainInstance *>(found.front())) {
                        ImGui::SameLine();
                        if (ImGui::SmallButton("View")) {
                            const float distance = std::max(20.0f, terrain->size() * 0.1f);
                            session_->camera.position = {distance, terrain->heightAt(distance, distance) + distance * 0.6f, distance};
                            session_->camera.yaw = 0.78539816f;
                            session_->camera.pitch = -0.45f;
                        }
                    }
                    if (found.size() > 1) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("%zu in scene", found.size());
                    }
                }
                ImGui::PopID();
            }
        };
        group("Terrain", {"Terrain", "Forest", "Grass"});
        group("Sky and atmosphere", {"Sky", "Atmosphere", "Clouds"});
        group("Screen effects", {"BloomEffect", "ExposureEffect", "SunRaysEffect", "DepthOfFieldEffect",
                                  "AmbientOcclusionEffect", "MotionBlurEffect", "FilmEffect", "Vignette"});
        ImGui::End();
    }

    // ---- Animation editor ------------------------------------------------------------

    namespace {
        constexpr float kAnimationKeyEpsilon = 1.0e-4f;

        [[nodiscard]] std::size_t animationValuesPerKey(const types::AnimationInterpolation interpolation) {
            return interpolation == types::AnimationInterpolation::CubicSpline ? 3 : 1;
        }

        [[nodiscard]] const char *animationInterpolationLabel(const types::AnimationInterpolation interpolation) {
            switch (interpolation) {
                case types::AnimationInterpolation::Step: return "Step";
                case types::AnimationInterpolation::Linear: return "Linear";
                case types::AnimationInterpolation::CubicSpline: return "Cubic";
            }
            return "Linear";
        }

        [[nodiscard]] types::AnimationChannelData *findAnimationChannel(
            types::AnimationClipData &clip, const std::string_view target,
            const types::AnimationProperty property) {
            for (types::AnimationChannelData &channel : clip.channels)
                if (channel.target == target && channel.property == property)
                    return &channel;
            return nullptr;
        }

        [[nodiscard]] const types::AnimationChannelData *findAnimationChannel(
            const types::AnimationClipData &clip, const std::string_view target,
            const types::AnimationProperty property) {
            for (const types::AnimationChannelData &channel : clip.channels)
                if (channel.target == target && channel.property == property)
                    return &channel;
            return nullptr;
        }

        [[nodiscard]] bool animationChannelHasKey(const types::AnimationChannelData &channel,
                                                  const float time) {
            for (const float keyTime : channel.times)
                if (std::abs(keyTime - time) <= kAnimationKeyEpsilon)
                    return true;
            return false;
        }

        [[nodiscard]] std::optional<std::size_t> animationKeyIndexAt(
            const types::AnimationChannelData &channel, const float time) {
            for (std::size_t key = 0; key < channel.times.size(); ++key)
                if (std::abs(channel.times[key] - time) <= kAnimationKeyEpsilon)
                    return key;
            return std::nullopt;
        }

        [[nodiscard]] float animationLastKeyTime(const types::AnimationClipData &clip) {
            float last = 0.0f;
            for (const types::AnimationChannelData &channel : clip.channels)
                if (!channel.times.empty())
                    last = std::max(last, channel.times.back());
            return last;
        }

        // The clip's rest pose is what an Animator on a different rig uses to
        // turn local transforms into offsets. Capture it from the rig that the
        // clip is authored against, once per keyed target.
        void ensureAnimationRest(types::AnimationClipData &clip, const engine::Skeleton &skeleton,
                                 const std::string &target) {
            if (std::any_of(clip.rest.begin(), clip.rest.end(),
                            [&](const types::AnimationRestData &rest) { return rest.target == target; }))
                return;
            const auto joint = skeleton.findJoint(target);
            if (!joint)
                return;
            std::vector<glm::mat4> matrices(skeleton.jointCount());
            skeleton.modelMatrices(skeleton.restPose(), matrices);
            glm::quat parentRotation{1.0f, 0.0f, 0.0f, 0.0f};
            if (const auto parent = skeleton.parent(*joint); parent && *parent < matrices.size())
                parentRotation = glm::normalize(glm::quat_cast(glm::mat3{matrices[*parent]}));
            const engine::JointTransform &rest = skeleton.rest(*joint);
            types::AnimationRestData entry;
            entry.target = target;
            entry.translation = rest.translation;
            entry.rotation = rest.rotation;
            entry.scale = rest.scale;
            entry.parentRotation = parentRotation;
            clip.rest.push_back(std::move(entry));
        }

        // Inserts or updates a key at `time`. A drag on a pose field calls this
        // every frame; nearby times reuse the same key so a drag does not
        // create a cloud of keys.
        void setAnimationKey(types::AnimationClipData &clip, const engine::Skeleton &skeleton,
                             const std::string &target, const types::AnimationProperty property,
                             const float time, glm::vec4 value,
                             const types::AnimationInterpolation interpolation) {
            if (!std::isfinite(time) || time < 0.0f)
                return;
            if (property == types::AnimationProperty::Rotation) {
                const glm::quat rotation{value.w, value.x, value.y, value.z};
                if (glm::length(rotation) > 1.0e-8f) {
                    const glm::quat normalized = glm::normalize(rotation);
                    value = {normalized.x, normalized.y, normalized.z, normalized.w};
                }
            }
            ensureAnimationRest(clip, skeleton, target);
            types::AnimationChannelData *channel = findAnimationChannel(clip, target, property);
            if (channel == nullptr) {
                clip.channels.push_back({});
                channel = &clip.channels.back();
                channel->target = target;
                channel->property = property;
                channel->interpolation = interpolation;
            }
            const std::size_t perKey = animationValuesPerKey(channel->interpolation);
            const auto position = std::lower_bound(channel->times.begin(), channel->times.end(), time);
            const std::size_t index = static_cast<std::size_t>(position - channel->times.begin());
            if (position != channel->times.end() && std::abs(*position - time) <= kAnimationKeyEpsilon) {
                channel->values[index * perKey + (perKey == 3 ? 1 : 0)] = value;
            } else {
                channel->times.insert(position, time);
                if (perKey == 3) {
                    channel->values.insert(channel->values.begin() + static_cast<std::ptrdiff_t>(index * perKey),
                                           glm::vec4{0.0f});
                    channel->values.insert(channel->values.begin() + static_cast<std::ptrdiff_t>(index * perKey + 1),
                                           value);
                    channel->values.insert(channel->values.begin() + static_cast<std::ptrdiff_t>(index * perKey + 2),
                                           glm::vec4{0.0f});
                } else {
                    channel->values.insert(channel->values.begin() + static_cast<std::ptrdiff_t>(index), value);
                }
            }
            clip.duration = std::max(clip.duration, time);
        }

        [[nodiscard]] bool eraseAnimationKey(types::AnimationClipData &clip, const std::string_view target,
                                             const types::AnimationProperty property,
                                             const std::size_t key) {
            for (auto channel = clip.channels.begin(); channel != clip.channels.end(); ++channel) {
                if (channel->target != target || channel->property != property)
                    continue;
                if (key >= channel->times.size())
                    return false;
                const std::size_t perKey = animationValuesPerKey(channel->interpolation);
                channel->times.erase(channel->times.begin() + static_cast<std::ptrdiff_t>(key));
                channel->values.erase(channel->values.begin() + static_cast<std::ptrdiff_t>(key * perKey),
                                      channel->values.begin() + static_cast<std::ptrdiff_t>((key + 1) * perKey));
                if (channel->times.empty())
                    clip.channels.erase(channel);
                return true;
            }
            return false;
        }

        void setAnimationInterpolation(types::AnimationClipData &clip, const std::string_view target,
                                       const types::AnimationProperty property,
                                       const types::AnimationInterpolation interpolation) {
            types::AnimationChannelData *channel = findAnimationChannel(clip, target, property);
            if (channel == nullptr || channel->interpolation == interpolation)
                return;
            const std::size_t oldPerKey = animationValuesPerKey(channel->interpolation);
            std::vector<glm::vec4> centers;
            centers.reserve(channel->times.size());
            for (std::size_t key = 0; key < channel->times.size(); ++key)
                centers.push_back(channel->values[key * oldPerKey + (oldPerKey == 3 ? 1 : 0)]);
            channel->interpolation = interpolation;
            const std::size_t newPerKey = animationValuesPerKey(interpolation);
            channel->values.clear();
            channel->values.reserve(centers.size() * newPerKey);
            for (const glm::vec4 &center : centers) {
                if (newPerKey == 3) {
                    channel->values.push_back(glm::vec4{0.0f});
                    channel->values.push_back(center);
                    channel->values.push_back(glm::vec4{0.0f});
                } else {
                    channel->values.push_back(center);
                }
            }
        }

        // Authored clips hold their final pose through the end of the timeline.
        // The runtime samples the last key, so append a hold key at the authored
        // duration before saving (otherwise a 2 s clip with a key at 1 s ends at
        // 1 s when a script plays it).
        [[nodiscard]] types::AnimationClipData finalizeAnimation(types::AnimationClipData clip) {
            const float last = animationLastKeyTime(clip);
            clip.duration = std::max(clip.duration, last);
            for (types::AnimationChannelData &channel : clip.channels) {
                if (channel.times.empty() || channel.times.back() >= clip.duration - kAnimationKeyEpsilon)
                    continue;
                const std::size_t perKey = animationValuesPerKey(channel.interpolation);
                const glm::vec4 held = channel.values[(channel.times.size() - 1) * perKey +
                                                      (perKey == 3 ? 1 : 0)];
                channel.times.push_back(clip.duration);
                if (perKey == 3) {
                    channel.values.push_back(glm::vec4{0.0f});
                    channel.values.push_back(held);
                    channel.values.push_back(glm::vec4{0.0f});
                } else {
                    channel.values.push_back(held);
                }
            }
            return clip;
        }

        [[nodiscard]] std::string animationFileStem(std::string_view name) {
            std::string stem;
            for (const char character : name) {
                const auto byte = static_cast<unsigned char>(character);
                if (std::isalnum(byte)) {
                    stem += static_cast<char>(std::tolower(byte));
                } else if (!stem.empty() && stem.back() != '-') {
                    stem += '-';
                }
            }
            while (!stem.empty() && stem.back() == '-')
                stem.pop_back();
            return stem.empty() ? std::string{"animation"} : stem;
        }

        // ---- Dope sheet helpers ----------------------------------------------------

        [[nodiscard]] std::int64_t animationKeyTick(const float time) {
            return static_cast<std::int64_t>(std::llround(static_cast<double>(time) * 10000.0));
        }

        [[nodiscard]] AnimationKeyId animationKeyId(const std::string_view target,
                                                    const types::AnimationProperty property, const float time) {
            return {std::string{target}, property, animationKeyTick(time)};
        }

        [[nodiscard]] glm::vec4 animationKeyValue(const types::AnimationChannelData &channel, const std::size_t key) {
            const std::size_t perKey = animationValuesPerKey(channel.interpolation);
            return channel.values[key * perKey + (perKey == 3 ? 1 : 0)];
        }

        struct MovedKeys {
            types::AnimationClipData clip;
            std::set<AnimationKeyId> selection;
        };

        // Shifts every selected key by `delta` seconds, from the clip as it was
        // when the drag began. A moved key replaces any key it lands on, like
        // Studio. Returns the clip and the selection at the keys' new times.
        [[nodiscard]] MovedKeys moveAnimationKeys(const types::AnimationClipData &origin,
                                                  const std::set<AnimationKeyId> &selection, const float delta) {
            MovedKeys result;
            result.clip = origin;
            struct Entry {
                float time{};
                std::array<glm::vec4, 3> values{};
                bool moved{};
            };
            for (types::AnimationChannelData &channel : result.clip.channels) {
                const std::size_t perKey = animationValuesPerKey(channel.interpolation);
                std::vector<Entry> entries;
                entries.reserve(channel.times.size());
                std::vector<float> movedTimes;
                for (std::size_t key = 0; key < channel.times.size(); ++key) {
                    Entry entry;
                    entry.moved = selection.contains(animationKeyId(channel.target, channel.property,
                                                                    channel.times[key]));
                    entry.time = entry.moved ? std::max(0.0f, channel.times[key] + delta) : channel.times[key];
                    for (std::size_t slot = 0; slot < perKey; ++slot)
                        entry.values[slot] = channel.values[key * perKey + slot];
                    if (entry.moved)
                        movedTimes.push_back(entry.time);
                    entries.push_back(entry);
                }
                if (movedTimes.empty())
                    continue;
                std::sort(movedTimes.begin(), movedTimes.end());
                const auto collides = [&](const float time) {
                    const auto next = std::lower_bound(movedTimes.begin(), movedTimes.end(),
                                                       time - kAnimationKeyEpsilon);
                    return next != movedTimes.end() && *next <= time + kAnimationKeyEpsilon;
                };
                std::vector<Entry> kept;
                kept.reserve(entries.size());
                for (const Entry &entry : entries)
                    if (entry.moved || !collides(entry.time))
                        kept.push_back(entry);
                std::stable_sort(kept.begin(), kept.end(),
                                 [](const Entry &a, const Entry &b) { return a.time < b.time; });
                channel.times.clear();
                channel.values.clear();
                for (const Entry &entry : kept) {
                    if (!channel.times.empty() && entry.time - channel.times.back() <= kAnimationKeyEpsilon)
                        continue;
                    channel.times.push_back(entry.time);
                    for (std::size_t slot = 0; slot < perKey; ++slot)
                        channel.values.push_back(entry.values[slot]);
                    if (entry.moved)
                        result.selection.insert(animationKeyId(channel.target, channel.property, entry.time));
                }
            }
            result.clip.duration = std::max(origin.duration, animationLastKeyTime(result.clip));
            return result;
        }

        // Ruler spacing in frames: labelled steps, then the minor tick spacing.
        struct RulerStep {
            int major;
            int minor;
        };
        constexpr std::array<RulerStep, 13> kRulerSteps{{
            {1, 1}, {2, 1}, {5, 1}, {10, 2}, {15, 5}, {30, 5}, {60, 10}, {150, 30}, {300, 60},
            {600, 120}, {1800, 300}, {3600, 600}, {18000, 3000},
        }};

        // Studio's "seconds:frame" timecode.
        [[nodiscard]] std::string animationTimecode(const int frame, const int fps) {
            char text[32];
            std::snprintf(text, sizeof(text), "%d:%02d", frame / std::max(1, fps), frame % std::max(1, fps));
            return text;
        }

        // One keyframe glyph on the sheet. A joint's summary row folds the keys
        // of its three property tracks at the same time into one glyph.
        struct DopeGlyph {
            ImVec2 center{};
            int row{};
            float time{};
            types::AnimationInterpolation interpolation{};
            std::vector<AnimationKeyId> ids;
            bool selected{};
        };

        struct DopeRow {
            std::string target;
            // Index into the rig's skeleton, or -1 for a clip target the rig lacks.
            int joint{-1};
            // -1 for the joint's summary row, else a types::AnimationProperty.
            int property{-1};
            int depth{};
            bool expanded{};
        };

        constexpr std::array<types::AnimationProperty, 3> kPoseProperties{
            types::AnimationProperty::Translation, types::AnimationProperty::Rotation,
            types::AnimationProperty::Scale,
        };

        [[nodiscard]] const char *dopePropertyLabel(const int property) {
            switch (static_cast<types::AnimationProperty>(property)) {
                case types::AnimationProperty::Translation: return "Position";
                case types::AnimationProperty::Rotation: return "Rotation";
                case types::AnimationProperty::Scale: return "Scale";
                case types::AnimationProperty::FieldOfView: return "Field of view";
            }
            return "";
        }

        void drawDopeKeyGlyph(ImDrawList *draw, const ImVec2 center, const types::AnimationInterpolation interpolation,
                              const ImU32 fill, const ImU32 outline, const float radius) {
            switch (interpolation) {
                case types::AnimationInterpolation::Step:
                    draw->AddRectFilled({center.x - radius * 0.8f, center.y - radius * 0.8f},
                                        {center.x + radius * 0.8f, center.y + radius * 0.8f}, fill);
                    draw->AddRect({center.x - radius * 0.8f, center.y - radius * 0.8f},
                                  {center.x + radius * 0.8f, center.y + radius * 0.8f}, outline);
                    break;
                case types::AnimationInterpolation::CubicSpline:
                    draw->AddCircleFilled(center, radius, fill, 12);
                    draw->AddCircle(center, radius, outline, 12);
                    break;
                case types::AnimationInterpolation::Linear:
                    draw->AddQuadFilled({center.x, center.y - radius}, {center.x + radius, center.y},
                                        {center.x, center.y + radius}, {center.x - radius, center.y}, fill);
                    draw->AddQuad({center.x, center.y - radius}, {center.x + radius, center.y},
                                  {center.x, center.y + radius}, {center.x - radius, center.y}, outline);
                    break;
            }
        }
    }

    void EditorApp::openAnimationEditor(const std::string &assetId, const int clipIndex) {
        stopAnimationPreview();
        animationWorkspace_ = AnimationWorkspace::Imported;
        Panel &state = panel("animation");
        state.visible = true;
        persistPanels();
        animationAsset_ = assetId;
        animationModelAsset_.clear();
        animationRequestedClip_ = clipIndex;
        animationClip_.reset();
        animationClipIndex_ = -1;
        animationTime_ = 0.0f;
        animationPlaying_ = false;
        animationError_.clear();
    }

    void EditorApp::resetAnimationView() {
        animationZoom_ = 0.0f;
        animationScroll_ = 0.0f;
        animationRowScroll_ = 0.0f;
        animationExpanded_.clear();
        animationKeySelection_.clear();
        animationDrag_ = DopeDrag::None;
        animationDragMoved_ = false;
        animationDragSelection_.clear();
    }

    void EditorApp::resetAnimationAuthoring() {
        resetAnimationView();
        stopAnimationPreview();
        animationAuthorRigPath_.clear();
        animationDraft_ = {};
        animationAuthoredAsset_.clear();
        animationDraftPath_.clear();
        animationDraftOpen_ = false;
        animationDraftDirty_ = false;
        animationConfirmClose_ = false;
        animationJoint_ = -1;
        animationAuthorError_.clear();
        animationAuthorStatus_.clear();
        animationUndo_.clear();
        animationRedo_.clear();
        animationEditBefore_.clear();
        animationEditPushed_ = false;
        animationTime_ = 0.0f;
        animationPlaying_ = false;
        if (animationWorkspace_ == AnimationWorkspace::Authoring)
            animationClip_.reset();
        animationWorkspace_ = AnimationWorkspace::Authoring;
    }

    void EditorApp::startNewAnimation() {
        if (session_ == nullptr || animationDraftOpen_)
            return;
        stopAnimationPreview();
        engine::MeshPartInstance *rig = nullptr;
        for (engine::Instance *instance : session_->selection()) {
            auto *part = dynamic_cast<engine::MeshPartInstance *>(instance);
            if (part != nullptr && part->skinned()) {
                rig = part;
                break;
            }
        }
        if (rig == nullptr) {
            for (engine::Instance *instance : engine_.world().descendants()) {
                auto *part = dynamic_cast<engine::MeshPartInstance *>(instance);
                if (part != nullptr && part->skinned()) {
                    rig = part;
                    break;
                }
            }
        }
        animationWorkspace_ = AnimationWorkspace::Authoring;
        panel("animation").visible = true;
        persistPanels();
        if (rig == nullptr) {
            animationAuthorError_ =
                "Add or select a skinned MeshPart first; a clip is authored against a rig's joints.";
            return;
        }
        types::AnimationClipData draft;
        draft.name = "New Animation";
        draft.duration = 2.0f;
        animationDraft_ = std::move(draft);
        animationAuthoredAsset_.clear();
        animationDraftPath_.clear();
        animationDraftOpen_ = true;
        animationDraftDirty_ = true;
        animationConfirmClose_ = false;
        animationAuthorRigPath_ = pathOf(*rig);
        animationRigPath_ = animationAuthorRigPath_;
        animationJoint_ = rig->skin()->skeleton->jointCount() > 0 ? 0 : -1;
        animationTime_ = 0.0f;
        animationPlaying_ = false;
        animationSpeed_ = 1.0f;
        animationLoop_ = true;
        animationUndo_.clear();
        animationRedo_.clear();
        animationEditBefore_.clear();
        animationEditPushed_ = false;
        animationAuthorError_.clear();
        animationAuthorStatus_ = "New clip. Pick a joint, then drag a transform to key it.";
        resetAnimationView();
        session_->select(rig);
        refreshAnimationClip();
    }

    void EditorApp::openAnimationAsset(const std::string &assetId) {
        if (session_ == nullptr)
            return;
        stopAnimationPreview();
        animationWorkspace_ = AnimationWorkspace::Authoring;
        panel("animation").visible = true;
        persistPanels();
        try {
            const auto record = session_->assets().find(assetId);
            if (!record || record->type != "animation")
                throw std::runtime_error("asset is not an authored animation");
            types::AnimationClipData draft = engine::parseAnimationDocument(
                engine::scene::readFile(session_->project().resolve(record->source)));
            if (draft.name.empty())
                draft.name = record->source.stem().string();
            animationDraft_ = std::move(draft);
            animationAuthoredAsset_ = record->id;
            animationDraftPath_ = record->source.generic_string();
            animationDraftOpen_ = true;
            animationDraftDirty_ = false;
            animationConfirmClose_ = false;
            animationTime_ = 0.0f;
            animationPlaying_ = false;
            animationSpeed_ = 1.0f;
            animationLoop_ = true;
            animationUndo_.clear();
            animationRedo_.clear();
            animationEditBefore_.clear();
            animationEditPushed_ = false;
            animationAuthorError_.clear();
            animationAuthorStatus_ = "Opened " + record->source.filename().string() + ".";
            resetAnimationView();

            // Prefer the rig that shares the most target names with the clip.
            std::set<std::string_view> targets;
            for (const types::AnimationChannelData &channel : animationDraft_.channels)
                targets.insert(channel.target);
            engine::MeshPartInstance *best = nullptr;
            std::size_t bestMatched = 0;
            engine::MeshPartInstance *fallback = nullptr;
            for (engine::Instance *instance : engine_.world().descendants()) {
                auto *part = dynamic_cast<engine::MeshPartInstance *>(instance);
                if (part == nullptr || !part->skinned())
                    continue;
                if (fallback == nullptr)
                    fallback = part;
                std::size_t matched = 0;
                for (const std::string_view target : targets)
                    if (part->skin()->skeleton->findJoint(target))
                        ++matched;
                if (matched > bestMatched) {
                    bestMatched = matched;
                    best = part;
                }
            }
            if (best == nullptr)
                best = fallback;
            if (best != nullptr) {
                animationAuthorRigPath_ = pathOf(*best);
                animationRigPath_ = animationAuthorRigPath_;
                int selected = 0;
                for (const types::AnimationChannelData &channel : animationDraft_.channels) {
                    if (const auto joint = best->skin()->skeleton->findJoint(channel.target)) {
                        selected = static_cast<int>(*joint);
                        break;
                    }
                }
                animationJoint_ = selected;
                session_->select(best);
            } else {
                animationAuthorRigPath_.clear();
                animationJoint_ = -1;
            }
            refreshAnimationClip();
        } catch (const std::exception &error) {
            animationAuthorError_ = std::string{"Cannot open animation: "} + error.what();
            log_.error(LogSource::Assets, animationAuthorError_);
        }
    }

    void EditorApp::refreshAnimationClip() {
        if (!animationDraftOpen_) {
            if (animationWorkspace_ == AnimationWorkspace::Authoring)
                animationClip_.reset();
            return;
        }
        try {
            animationClip_ = std::make_shared<const engine::AnimationClip>(animationDraft_);
        } catch (const std::exception &error) {
            animationClip_.reset();
            animationAuthorError_ = std::string{"Cannot preview clip: "} + error.what();
        }
    }

    void EditorApp::saveAnimation() {
        if (session_ == nullptr || !animationDraftOpen_)
            return;
        if (animationDraft_.name.empty()) {
            animationAuthorError_ = "Give the clip a name before saving.";
            return;
        }
        if (animationDraft_.channels.empty()) {
            animationAuthorError_ = "Key at least one joint transform before saving.";
            return;
        }
        try {
            types::AnimationClipData saved = finalizeAnimation(animationDraft_);
            // Construct the runtime clip first: this rejects malformed keys
            // before anything is written or registered.
            const engine::AnimationClip validated{saved};
            (void)validated;
            const bool isNew = animationAuthoredAsset_.empty();
            fs::path path;
            std::string relative;
            if (!isNew) {
                const auto record = session_->assets().find(animationAuthoredAsset_);
                if (!record || record->type != "animation")
                    throw std::runtime_error("the saved clip asset no longer exists");
                path = session_->project().resolve(record->source);
                relative = record->source.generic_string();
            } else {
                if (session_->project().assetRoots.empty())
                    throw std::runtime_error("the project has no asset root");
                const fs::path directory = session_->project().resolve(
                    session_->project().assetRoots.front(), false) / "animations";
                std::error_code error;
                fs::create_directories(directory, error);
                if (error)
                    throw std::runtime_error("cannot create the clip directory: " + error.message());
                const std::string stem = animationFileStem(saved.name);
                path = directory / (stem + std::string{engine::kAnimationDocumentExtension});
                const auto occupied = [&](const fs::path &candidate) {
                    return fs::exists(candidate, error) ||
                           fs::exists(fs::path{candidate.string() + ".yorkasset"}, error);
                };
                for (int suffix = 2; occupied(path); ++suffix)
                    path = directory / (stem + "-" + std::to_string(suffix) +
                                       std::string{engine::kAnimationDocumentExtension});
                relative = path.lexically_relative(
                    session_->project().manifest.parent_path()).generic_string();
            }
            engine::scene::writeFileAtomically(path, engine::serializeAnimationDocument(saved));
            if (isNew) {
                const engine::AssetRecord record = session_->assets().registerSource(relative);
                animationAuthoredAsset_ = record.id;
                animationDraftPath_ = record.source.generic_string();
            } else {
                animationDraftPath_ = relative;
            }
            animationDraft_ = std::move(saved);
            animationDraftDirty_ = false;
            animationConfirmClose_ = false;
            animationTime_ = std::clamp(animationTime_, 0.0f,
                                        std::max(animationDraft_.duration, animationLastKeyTime(animationDraft_)));
            animationAuthorError_.clear();
            animationAuthorStatus_ = "Saved " + animationDraftPath_ +
                (isNew ? " as " + animationAuthoredAsset_ : std::string{});
            animationAssetsNextScan_ = {};
            nextAssetScan_ = {};
            refreshAnimationClip();
            log_.info(LogSource::Assets, animationAuthorStatus_);
        } catch (const std::exception &error) {
            animationAuthorError_ = std::string{"Cannot save animation: "} + error.what();
            log_.error(LogSource::Assets, animationAuthorError_);
        }
    }

    void EditorApp::pushAnimationHistory() {
        if (!animationDraftOpen_)
            return;
        try {
            animationUndo_.push_back(engine::serializeAnimationDocument(animationDraft_));
            if (animationUndo_.size() > 64)
                animationUndo_.erase(animationUndo_.begin());
            animationRedo_.clear();
            animationDraftDirty_ = true;
        } catch (const std::exception &error) {
            animationAuthorError_ = std::string{"Cannot record animation edit: "} + error.what();
        }
    }

    void EditorApp::undoAnimation() {
        if (animationUndo_.empty() || !animationDraftOpen_)
            return;
        try {
            animationRedo_.push_back(engine::serializeAnimationDocument(animationDraft_));
            types::AnimationClipData restored = engine::parseAnimationDocument(animationUndo_.back());
            animationUndo_.pop_back();
            animationDraft_ = std::move(restored);
            animationDraftDirty_ = true;
            animationEditBefore_.clear();
            animationEditPushed_ = false;
            animationTime_ = std::clamp(animationTime_, 0.0f,
                                        std::max(animationDraft_.duration, animationLastKeyTime(animationDraft_)));
            animationAuthorStatus_ = "Undo";
            animationKeySelection_.clear();
            refreshAnimationClip();
        } catch (const std::exception &error) {
            animationAuthorError_ = std::string{"Cannot undo animation edit: "} + error.what();
        }
    }

    void EditorApp::redoAnimation() {
        if (animationRedo_.empty() || !animationDraftOpen_)
            return;
        try {
            animationUndo_.push_back(engine::serializeAnimationDocument(animationDraft_));
            types::AnimationClipData restored = engine::parseAnimationDocument(animationRedo_.back());
            animationRedo_.pop_back();
            animationDraft_ = std::move(restored);
            animationDraftDirty_ = true;
            animationEditBefore_.clear();
            animationEditPushed_ = false;
            animationTime_ = std::clamp(animationTime_, 0.0f,
                                        std::max(animationDraft_.duration, animationLastKeyTime(animationDraft_)));
            animationAuthorStatus_ = "Redo";
            animationKeySelection_.clear();
            refreshAnimationClip();
        } catch (const std::exception &error) {
            animationAuthorError_ = std::string{"Cannot redo animation edit: "} + error.what();
        }
    }

    void EditorApp::stopAnimationPreview() {
        if (!animationRigPath_.empty() && session_ != nullptr) {
            if (auto *rig = dynamic_cast<engine::MeshPartInstance *>(
                    resolvePath(engine_.world(), animationRigPath_)); rig != nullptr && rig->skinned())
                rig->resetPose();
        }
        animationRigPath_.clear();
    }

    void EditorApp::applyAnimationPreview() {
        if (!animationClip_ || animationRigPath_.empty() || session_ == nullptr)
            return;
        auto *rig = dynamic_cast<engine::MeshPartInstance *>(resolvePath(engine_.world(), animationRigPath_));
        if (rig == nullptr || !rig->skinned())
            return;
        const engine::Skeleton &skeleton = *rig->skin()->skeleton;
        // Undriven joints stay at rest, exactly like an Animator blending onto
        // the skeleton's base pose.
        std::vector<engine::JointTransform> pose = skeleton.restPose();
        for (const engine::AnimationClip::Target &target : animationClip_->targets()) {
            const auto joint = skeleton.findJoint(target.name);
            if (!joint)
                continue;
            engine::JointTransform &local = pose[*joint];
            if (target.translation) {
                const glm::vec4 value = animationClip_->sample(*target.translation, animationTime_);
                local.translation = {value.x, value.y, value.z};
            }
            if (target.rotation)
                local.rotation = engine::quatFromXyzw(animationClip_->sample(*target.rotation, animationTime_));
            if (target.scale) {
                const glm::vec4 value = animationClip_->sample(*target.scale, animationTime_);
                local.scale = {value.x, value.y, value.z};
            }
        }
        for (std::size_t joint = 0; joint < pose.size(); ++joint)
            rig->setJointLocal(static_cast<std::uint32_t>(joint), pose[joint]);
        rig->updateSkinning();
    }

    void EditorApp::updateAnimationPreview(const float deltaSeconds) {
        // Play and Run own the pose through the World's Animators; a preview
        // is an Edit-mode tool and must not fight them.
        if (session_ == nullptr) {
            stopAnimationPreview();
            return;
        }
        if (session_->mode() != PlayMode::Edit) {
            // Play and Run own the pose through the World's Animators. Keep the
            // authoring rig path: Stop rebuilds the World and the draft should
            // reconnect to the same rig when testing ends.
            stopAnimationPreview();
            return;
        }
        if (animationWorkspace_ == AnimationWorkspace::Authoring && animationDraftOpen_ &&
            animationRigPath_.empty() && !animationAuthorRigPath_.empty())
            animationRigPath_ = animationAuthorRigPath_;
        const float previewLength = animationWorkspace_ == AnimationWorkspace::Authoring && animationDraftOpen_
            ? std::max(animationDraft_.duration, animationClip_ ? animationClip_->length() : 0.0f)
            : animationClip_ ? animationClip_->length() : 0.0f;
        if (animationClip_ && animationPlaying_) {
            const float length = previewLength;
            animationTime_ += deltaSeconds * animationSpeed_;
            if (length <= 0.0f) {
                animationTime_ = 0.0f;
                animationPlaying_ = false;
            } else if (animationLoop_) {
                animationTime_ = std::fmod(std::fmod(animationTime_, length) + length, length);
            } else if (animationTime_ >= length) {
                animationTime_ = length;
                animationPlaying_ = false;
            } else if (animationTime_ < 0.0f) {
                animationTime_ = 0.0f;
                animationPlaying_ = false;
            }
        }
        if (animationRigPath_.empty())
            return;
        const auto *rig = dynamic_cast<engine::MeshPartInstance *>(resolvePath(engine_.world(), animationRigPath_));
        if (rig == nullptr || !rig->skinned()) {
            animationRigPath_.clear();
            if (animationWorkspace_ == AnimationWorkspace::Authoring)
                animationAuthorRigPath_.clear();
            return;
        }
        applyAnimationPreview();
    }

    void EditorApp::drawAnimationAuthoring() {
        const bool editing = session_ != nullptr && session_->mode() == PlayMode::Edit;
        if (!editing)
            animationPlaying_ = false;

        if (!animationDraftOpen_) {
            if (ImGui::Button("New Clip"))
                startNewAnimation();
            ImGui::SameLine();
            ImGui::TextDisabled("Pose a scene rig, key its joints, and save the clip as a project asset.");
            if (!animationAuthorError_.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kError));
                ImGui::TextWrapped("%s", animationAuthorError_.c_str());
                ImGui::PopStyleColor();
            }
            if (!animationAuthorStatus_.empty())
                ImGui::TextDisabled("%s", animationAuthorStatus_.c_str());
            ImGui::Separator();
            ImGui::TextDisabled("Authored clips");
            bool any = false;
            for (const engine::AssetRecord &record : animationAssets_) {
                if (record.type != "animation")
                    continue;
                any = true;
                ImGui::PushID(record.id.c_str());
                if (ImGui::Selectable(record.source.stem().string().c_str()))
                    openAnimationAsset(record.id);
                ImGui::SameLine();
                ImGui::TextDisabled("%s", record.source.generic_string().c_str());
                ImGui::PopID();
            }
            if (!any)
                ImGui::TextDisabled("No authored clips yet. New Clip saves under the first asset root, in animations/.");
            ImGui::TextDisabled("Scripts load a saved clip with Animator:LoadAnimation(\"<asset id>\").");
            return;
        }

        // ---- Toolbar ---------------------------------------------------------------
        const float fps = static_cast<float>(std::max(1, animationFps_));
        const float lastKey = animationLastKeyTime(animationDraft_);
        const float duration = std::max(animationDraft_.duration, lastKey);
        animationTime_ = std::clamp(animationTime_, 0.0f, duration);

        const ImGuiStyle &style = ImGui::GetStyle();
        // Keeps a toolbar on one line until it runs out of width, then wraps.
        const auto next = [&](const float width) {
            const float right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - style.WindowPadding.x;
            if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
                ImGui::SameLine();
        };
        using Glyph = std::function<void(ImDrawList *, ImVec2, ImVec2, ImU32)>;
        const auto iconGlyph = [](const ui::Icon icon) -> Glyph {
            return [icon](ImDrawList *draw, const ImVec2 a, const ImVec2 b, const ImU32 color) {
                ui::drawIcon(draw, icon, {a.x + 3.0f, a.y + 3.0f}, b.x - a.x - 6.0f, color);
            };
        };
        // A triangle pointing left or right, optionally with a bar at its tip.
        const auto arrowGlyph = [](const bool right, const bool bar) -> Glyph {
            return [right, bar](ImDrawList *draw, const ImVec2 a, const ImVec2 b, const ImU32 color) {
                const float radius = (b.y - a.y) * 0.24f;
                const ImVec2 mid{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
                const float dir = right ? 1.0f : -1.0f;
                const float shift = bar ? -dir * radius * 0.35f : 0.0f;
                draw->AddTriangleFilled({mid.x + shift + dir * radius, mid.y},
                                        {mid.x + shift - dir * radius, mid.y - radius * 1.15f},
                                        {mid.x + shift - dir * radius, mid.y + radius * 1.15f}, color);
                if (bar)
                    draw->AddRectFilled({mid.x + dir * radius * 1.15f - 1.0f, mid.y - radius * 1.15f},
                                        {mid.x + dir * radius * 1.15f + 1.0f, mid.y + radius * 1.15f}, color);
            };
        };
        const auto toolButton = [&](const char *id, const Glyph &glyph, const char *title, const char *body,
                                    const bool enabled = true, const bool active = false) {
            const float size = ImGui::GetFrameHeight();
            ImGui::PushID(id);
            ImGui::BeginDisabled(!enabled);
            const ImVec2 min = ImGui::GetCursorScreenPos();
            const bool pressed = ImGui::InvisibleButton("##tool", {size, size});
            const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
            ImDrawList *draw = ImGui::GetWindowDrawList();
            const ImVec2 max{min.x + size, min.y + size};
            if (active || hovered)
                draw->AddRectFilled(min, max, theme::u32(active ? theme::kAccentWash : theme::kSteel3), 2.0f);
            glyph(draw, min, max,
                  theme::u32(!enabled ? theme::kCeramicFaint : active ? theme::kAccent : theme::kCeramic));
            if (hovered)
                ui::tooltip(title, body);
            ImGui::EndDisabled();
            ImGui::PopID();
            return pressed;
        };

        const float spacing = style.ItemSpacing.x;
        if (toolButton("save", iconGlyph(ui::Icon::Save), "Save", "Write the clip to its .yorkanim asset."))
            saveAnimation();
        next(ImGui::GetFrameHeight());
        if (toolButton("close", iconGlyph(ui::Icon::Close), "Close clip", "Stop editing this clip.")) {
            if (animationDraftDirty_) {
                animationConfirmClose_ = true;
            } else {
                resetAnimationAuthoring();
                return;
            }
        }
        next(ImGui::GetFrameHeight());
        if (toolButton("undo", iconGlyph(ui::Icon::Undo), "Undo", "Step back one clip edit.", !animationUndo_.empty()))
            undoAnimation();
        next(ImGui::GetFrameHeight());
        if (toolButton("redo", iconGlyph(ui::Icon::Redo), "Redo", "Redo one clip edit.", !animationRedo_.empty()))
            redoAnimation();
        next(ImGui::GetFrameHeight() * 3.0f + spacing * 2.0f);
        if (toolButton("start", arrowGlyph(false, true), "Go to start", "Move the playhead to the first frame.",
                       duration > 0.0f)) {
            animationTime_ = 0.0f;
            animationPlaying_ = false;
        }
        next(ImGui::GetFrameHeight());
        if (toolButton("play", iconGlyph(animationPlaying_ ? ui::Icon::Pause : ui::Icon::Play),
                       animationPlaying_ ? "Pause" : "Play", "Preview the clip on the rig.", editing && duration > 0.0f,
                       animationPlaying_))
            animationPlaying_ = !animationPlaying_;
        next(ImGui::GetFrameHeight());
        if (toolButton("end", arrowGlyph(true, true), "Go to end", "Move the playhead to the last frame.",
                       duration > 0.0f)) {
            animationTime_ = duration;
            animationPlaying_ = false;
        }
        next(150.0f);
        {
            int frame = static_cast<int>(std::lround(animationTime_ * fps));
            ImGui::SetNextItemWidth(64.0f);
            if (ImGui::DragInt("##animationFrame", &frame, 0.25f, 0,
                               std::max(1, static_cast<int>(std::lround(duration * fps))), "%d f")) {
                animationTime_ = std::clamp(static_cast<float>(frame) / fps, 0.0f, duration);
                animationPlaying_ = false;
            }
            if (ImGui::IsItemHovered())
                ui::tooltip("Playhead", "Frame number. Drag or type to move the playhead.");
            ImGui::SameLine();
            ImGui::TextDisabled("%s", animationTimecode(static_cast<int>(std::lround(animationTime_ * fps)),
                                                        animationFps_).c_str());
        }
        next(60.0f);
        ImGui::Checkbox("Loop", &animationLoop_);
        next(110.0f);
        ImGui::SetNextItemWidth(70.0f);
        ImGui::DragFloat("##animationSpeed", &animationSpeed_, 0.01f, -3.0f, 3.0f, "%.2fx");
        if (ImGui::IsItemHovered())
            ui::tooltip("Playback speed", "Preview speed. Negative plays backwards.");
        next(120.0f);
        {
            float lengthInput = animationDraft_.duration;
            ImGui::SetNextItemWidth(90.0f);
            if (ImGui::DragFloat("##animationLength", &lengthInput, 0.01f, std::max(lastKey, 0.01f), 120.0f,
                                 "%.2f s")) {
                animationDraft_.duration = std::max(lengthInput, lastKey);
                animationDraftDirty_ = true;
                refreshAnimationClip();
            }
            if (ImGui::IsItemHovered())
                ui::tooltip("Length", "Clip length in seconds. The last pose holds to the end when saved.");
            ImGui::SameLine();
            ImGui::TextDisabled("Length");
        }
        next(200.0f);
        ImGui::SetNextItemWidth(200.0f);
        if (ui::inputText("##animationName", animationDraft_.name))
            animationDraftDirty_ = true;
        if (animationDraftDirty_) {
            next(60.0f);
            ImGui::TextColored(theme::vec4(theme::kWarning), "Unsaved");
        }

        // Rig binding. The clip addresses joints by name, so a different rig
        // can preview and edit the same animation when its names match.
        std::set<std::string> targetNames;
        for (const types::AnimationChannelData &channel : animationDraft_.channels)
            targetNames.insert(channel.target);
        struct RigMatch {
            engine::MeshPartInstance *rig{};
            std::size_t matched{};
        };
        std::vector<RigMatch> rigs;
        for (engine::Instance *instance : engine_.world().descendants()) {
            auto *part = dynamic_cast<engine::MeshPartInstance *>(instance);
            if (part == nullptr || !part->skinned())
                continue;
            std::size_t matched = 0;
            for (const std::string &target : targetNames)
                if (part->skin()->skeleton->findJoint(target))
                    ++matched;
            rigs.push_back({part, matched});
        }
        std::sort(rigs.begin(), rigs.end(), [](const RigMatch &a, const RigMatch &b) {
            if (a.matched != b.matched)
                return a.matched > b.matched;
            return a.rig->name() < b.rig->name();
        });
        engine::MeshPartInstance *activeRig = nullptr;
        if (!animationRigPath_.empty())
            activeRig = dynamic_cast<engine::MeshPartInstance *>(resolvePath(engine_.world(), animationRigPath_));
        if (activeRig == nullptr && !animationAuthorRigPath_.empty())
            activeRig = dynamic_cast<engine::MeshPartInstance *>(resolvePath(engine_.world(), animationAuthorRigPath_));

        ImGui::TextDisabled("Rig");
        ImGui::SameLine();
        if (rigs.empty()) {
            ImGui::TextDisabled("No skinned MeshParts in this scene. Add one before keying joints.");
        } else {
            const std::string rigLabel = activeRig != nullptr ? fullName(*activeRig) : "Choose a rig";
            ImGui::BeginDisabled(!editing);
            ImGui::SetNextItemWidth(210.0f);
            if (ImGui::BeginCombo("##animationRig", rigLabel.c_str())) {
                for (const RigMatch &match : rigs) {
                    ImGui::PushID(match.rig);
                    if (ImGui::Selectable(fullName(*match.rig).c_str(), match.rig == activeRig)) {
                        stopAnimationPreview();
                        animationAuthorRigPath_ = pathOf(*match.rig);
                        animationRigPath_ = animationAuthorRigPath_;
                        animationJoint_ = match.rig->skin()->skeleton->jointCount() > 0 ? 0 : -1;
                        session_->select(match.rig);
                    }
                    ImGui::SameLine();
                    ImGui::TextDisabled("%zu/%zu targets", match.matched, targetNames.size());
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ui::tooltip("Rig", "The skinned MeshPart that previews and receives keys. Keys apply to joints with "
                                   "matching names.");
        }
        std::vector<std::string> missing;
        if (activeRig != nullptr)
            for (const std::string &target : targetNames)
                if (!activeRig->skin()->skeleton->findJoint(target))
                    missing.push_back(target);
        next(120.0f);
        {
            const char *interpolations[] = {"Step", "Linear"};
            ImGui::SetNextItemWidth(80.0f);
            ImGui::Combo("##animationNewKeys", &animationNewInterpolation_, interpolations, 2);
            if (ImGui::IsItemHovered())
                ui::tooltip("New key interpolation", "How a track blends into keys you create from now on.");
        }
        next(130.0f);
        ImGui::Checkbox("Snap to frames", &animationSnap_);
        next(70.0f);
        {
            const char *rates[] = {"24 fps", "30 fps", "60 fps"};
            const int rateValues[] = {24, 30, 60};
            int rateIndex = animationFps_ == 24 ? 0 : animationFps_ == 60 ? 2 : 1;
            ImGui::SetNextItemWidth(78.0f);
            if (ImGui::Combo("##animationFps", &rateIndex, rates, 3))
                animationFps_ = rateValues[rateIndex];
            if (ImGui::IsItemHovered())
                ui::tooltip("Frame rate", "Sets the ruler's frame grid and snapping. Keys are stored in seconds.");
        }
        next(110.0f);
        ImGui::Checkbox("Keyed only", &animationKeyedOnly_);
        if (ImGui::IsItemHovered())
            ui::tooltip("Keyed only", "Hide joints that have no keys.");
        next(150.0f);
        ImGui::SetNextItemWidth(150.0f);
        ui::inputText("##animationTrackFilter", animationTrackFilter_);
        if (animationTrackFilter_.empty() && !ImGui::IsItemActive()) {
            const ImVec2 min = ImGui::GetItemRectMin();
            ImGui::GetWindowDrawList()->AddText({min.x + style.FramePadding.x, min.y + style.FramePadding.y},
                                                theme::u32(theme::kCeramicFaint), "Filter tracks");
        }
        if (!missing.empty()) {
            next(160.0f);
            ImGui::TextColored(theme::vec4(theme::kWarning), "%zu target(s) not on this rig", missing.size());
            if (ImGui::IsItemHovered()) {
                std::string list;
                for (const std::string &target : missing)
                    list += target + "\n";
                ui::tooltip("Targets without a joint", list);
            }
        }

        if (animationConfirmClose_) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kWarning));
            ImGui::TextUnformatted("Discard the unsaved changes to this clip?");
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::SmallButton("Discard changes")) {
                resetAnimationAuthoring();
                return;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Keep editing"))
                animationConfirmClose_ = false;
        }
        if (!animationAuthorError_.empty())
            ImGui::TextColored(theme::vec4(theme::kError), "%s", animationAuthorError_.c_str());
        else if (!editing)
            ImGui::TextDisabled("Stop the test to pose and key joints. The draft is kept.");
        else if (!animationAuthorStatus_.empty())
            ImGui::TextDisabled("%s", animationAuthorStatus_.c_str());

        // ---- Dope sheet ----------------------------------------------------------
        const engine::Skeleton *skeleton = activeRig != nullptr ? activeRig->skin()->skeleton.get() : nullptr;
        if (skeleton != nullptr &&
            (animationJoint_ < 0 || static_cast<std::size_t>(animationJoint_) >= skeleton->jointCount()))
            animationJoint_ = skeleton->jointCount() > 0 ? 0 : -1;

        // A joint's transform at the playhead, as the preview poses it.
        const auto poseAt = [&](const std::uint32_t joint) {
            engine::JointTransform current = skeleton->rest(joint);
            if (animationClip_ != nullptr) {
                if (const engine::AnimationClip::Target *keyed =
                        animationClip_->findTarget(skeleton->jointName(joint))) {
                    if (keyed->translation)
                        current.translation = glm::vec3{animationClip_->sample(*keyed->translation, animationTime_)};
                    if (keyed->rotation)
                        current.rotation = engine::quatFromXyzw(animationClip_->sample(*keyed->rotation,
                                                                                       animationTime_));
                    if (keyed->scale)
                        current.scale = glm::vec3{animationClip_->sample(*keyed->scale, animationTime_)};
                }
            }
            return current;
        };
        const auto propertyValue = [](const engine::JointTransform &pose, const types::AnimationProperty property) {
            switch (property) {
                case types::AnimationProperty::Translation:
                    return glm::vec4{pose.translation, 0.0f};
                case types::AnimationProperty::Rotation:
                    return glm::vec4{pose.rotation.x, pose.rotation.y, pose.rotation.z, pose.rotation.w};
                case types::AnimationProperty::Scale:
                    return glm::vec4{pose.scale, 0.0f};
                case types::AnimationProperty::FieldOfView:
                    break;
            }
            return glm::vec4{0.0f};
        };
        const auto newInterpolation = [&] {
            return animationNewInterpolation_ == 0 ? types::AnimationInterpolation::Step
                                                    : types::AnimationInterpolation::Linear;
        };
        // Keys one property (or all three, for property < 0) of a joint at the
        // playhead from the pose the rig shows now.
        const auto keyJointAtPlayhead = [&](const std::uint32_t joint, const int property) {
            if (skeleton == nullptr || !editing)
                return;
            pushAnimationHistory();
            const engine::JointTransform pose = poseAt(joint);
            const std::string &target = skeleton->jointName(joint);
            animationPlaying_ = false;
            for (const types::AnimationProperty candidate : kPoseProperties) {
                if (property >= 0 && static_cast<int>(candidate) != property)
                    continue;
                setAnimationKey(animationDraft_, *skeleton, target, candidate, animationTime_,
                                propertyValue(pose, candidate), newInterpolation());
                animationKeySelection_.insert(animationKeyId(target, candidate, animationTime_));
            }
            refreshAnimationClip();
        };
        const auto deleteSelectedKeys = [&] {
            if (animationKeySelection_.empty() || !editing)
                return;
            pushAnimationHistory();
            for (const AnimationKeyId &id : animationKeySelection_) {
                const auto *channel = findAnimationChannel(animationDraft_, id.target, id.property);
                if (channel == nullptr)
                    continue;
                for (std::size_t key = 0; key < channel->times.size(); ++key) {
                    if (animationKeyTick(channel->times[key]) == id.tick) {
                        (void)eraseAnimationKey(animationDraft_, id.target, id.property, key);
                        break;
                    }
                }
            }
            animationKeySelection_.clear();
            refreshAnimationClip();
        };
        const auto copySelectedKeys = [&] {
            animationClipboard_.clear();
            float earliest = std::numeric_limits<float>::max();
            for (const AnimationKeyId &id : animationKeySelection_) {
                const auto *channel = findAnimationChannel(animationDraft_, id.target, id.property);
                if (channel == nullptr)
                    continue;
                for (std::size_t key = 0; key < channel->times.size(); ++key) {
                    if (animationKeyTick(channel->times[key]) != id.tick)
                        continue;
                    animationClipboard_.push_back({id.target, id.property, channel->times[key],
                                                   animationKeyValue(*channel, key)});
                    earliest = std::min(earliest, channel->times[key]);
                    break;
                }
            }
            for (AnimationClipboardKey &key : animationClipboard_)
                key.offset -= earliest;
        };
        const auto pasteKeys = [&] {
            if (skeleton == nullptr || animationClipboard_.empty() || !editing)
                return;
            pushAnimationHistory();
            animationKeySelection_.clear();
            for (const AnimationClipboardKey &key : animationClipboard_) {
                const float time = animationTime_ + key.offset;
                setAnimationKey(animationDraft_, *skeleton, key.target, key.property, time, key.value,
                                newInterpolation());
                animationKeySelection_.insert(animationKeyId(key.target, key.property, time));
            }
            refreshAnimationClip();
        };

        constexpr float kPoseWidth = 290.0f;
        constexpr float kPoseHeight = 170.0f;
        const ImVec2 bodyAvail = ImGui::GetContentRegionAvail();
        const bool poseBeside = bodyAvail.x > 760.0f;
        const float sheetWidth = poseBeside ? bodyAvail.x - kPoseWidth - style.ItemSpacing.x : bodyAvail.x;
        const float sheetHeight = poseBeside ? bodyAvail.y : std::max(130.0f, bodyAvail.y - kPoseHeight - style.ItemSpacing.y);

        ImGui::BeginChild("##animationDope", {sheetWidth, sheetHeight}, ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImDrawList *draw = ImGui::GetWindowDrawList();
        const ImGuiIO &io = ImGui::GetIO();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 size = ImGui::GetContentRegionAvail();
        constexpr float kRulerHeight = 26.0f;
        constexpr float kBarHeight = 14.0f;
        constexpr float kRowHeight = 22.0f;
        constexpr float kSplitterWidth = 4.0f;
        animationTrackWidth_ = std::clamp(animationTrackWidth_, 130.0f, std::max(130.0f, size.x * 0.5f));
        const float nameWidth = animationTrackWidth_;
        const float keyX0 = origin.x + nameWidth + kSplitterWidth;
        const float keyX1 = origin.x + size.x;
        const float keyWidth = std::max(1.0f, keyX1 - keyX0);
        const float rowsY0 = origin.y + kRulerHeight;
        const float rowsY1 = std::max(rowsY0 + 1.0f, origin.y + size.y - kBarHeight);
        const float rowsHeight = rowsY1 - rowsY0;

        if (animationZoom_ <= 0.0f)
            animationZoom_ = keyWidth / std::max(duration * 1.08f, 0.5f);
        animationZoom_ = std::clamp(animationZoom_, 6.0f, 6000.0f);
        const auto viewSpan = [&] { return keyWidth / animationZoom_; };
        const auto extent = [&] { return std::max(duration * 1.1f, viewSpan()); };
        const auto clampScroll = [&] {
            animationScroll_ = std::clamp(animationScroll_, 0.0f, std::max(0.0f, extent() - viewSpan()));
        };
        const auto timeToX = [&](const float time) { return keyX0 + (time - animationScroll_) * animationZoom_; };
        const auto xToTime = [&](const float x) { return animationScroll_ + (x - keyX0) / animationZoom_; };
        const auto snapTime = [&](const float time) {
            return std::max(0.0f, animationSnap_ ? std::round(time * fps) / fps : time);
        };

        // Rows: every joint of the rig in hierarchy order, then clip targets
        // the rig lacks. A joint expands into its Position/Rotation/Scale tracks.
        std::unordered_map<std::string, std::array<const types::AnimationChannelData *, 3>> channelsByTarget;
        for (const types::AnimationChannelData &channel : animationDraft_.channels) {
            const auto slot = static_cast<std::size_t>(channel.property);
            if (slot < 3)
                channelsByTarget[channel.target][slot] = &channel;
        }
        const auto hasKeys = [&](const std::string &target) {
            const auto found = channelsByTarget.find(target);
            return found != channelsByTarget.end();
        };
        std::vector<DopeRow> rows;
        std::set<std::string> listed;
        const auto addRow = [&](const std::string &target, const int joint, const int depth, const bool expanded) {
            rows.push_back({target, joint, -1, depth, expanded});
            if (expanded)
                for (const types::AnimationProperty property : kPoseProperties)
                    rows.push_back({target, joint, static_cast<int>(property), depth + 1, false});
        };
        if (skeleton != nullptr) {
            std::vector<std::vector<std::uint32_t>> children(skeleton->jointCount());
            std::vector<std::uint32_t> roots;
            for (std::uint32_t joint = 0; joint < skeleton->jointCount(); ++joint) {
                if (const auto parent = skeleton->parent(joint))
                    children[*parent].push_back(joint);
                else
                    roots.push_back(joint);
            }
            const std::function<void(std::uint32_t, int)> visit = [&](const std::uint32_t joint, const int depth) {
                const std::string &name = skeleton->jointName(joint);
                const bool shown = (!animationKeyedOnly_ || hasKeys(name) || static_cast<int>(joint) == animationJoint_) &&
                                   ui::matchesFilter(name, animationTrackFilter_);
                if (shown) {
                    listed.insert(name);
                    addRow(name, static_cast<int>(joint), animationKeyedOnly_ ? 0 : depth,
                           animationExpanded_.contains(joint));
                }
                for (const std::uint32_t child : children[joint])
                    visit(child, depth + 1);
            };
            for (const std::uint32_t root : roots)
                visit(root, 0);
        }
        for (const std::string &target : targetNames) {
            if (skeleton != nullptr && skeleton->findJoint(target))
                continue;
            if (!ui::matchesFilter(target, animationTrackFilter_))
                continue;
            addRow(target, -1, 0, true);
        }
        const float contentHeight = static_cast<float>(rows.size()) * kRowHeight;
        animationRowScroll_ = std::clamp(animationRowScroll_, 0.0f, std::max(0.0f, contentHeight - rowsHeight));
        const auto rowTop = [&](const int row) {
            return rowsY0 + static_cast<float>(row) * kRowHeight - animationRowScroll_;
        };
        const int firstRow = std::max(0, static_cast<int>(std::floor(animationRowScroll_ / kRowHeight)));
        const int lastRow = std::min(static_cast<int>(rows.size()) - 1,
                                     static_cast<int>(std::ceil((animationRowScroll_ + rowsHeight) / kRowHeight)));

        // Wheel: Ctrl zooms time, Shift pans time, plain scrolls the tracks.
        const bool overSheet = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
                               io.MousePos.x >= origin.x && io.MousePos.x < keyX1 &&
                               io.MousePos.y >= origin.y && io.MousePos.y < origin.y + size.y;
        if (overSheet && (io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f)) {
            if (io.KeyCtrl && io.MouseWheel != 0.0f && io.MousePos.x >= keyX0) {
                const float anchor = xToTime(io.MousePos.x);
                animationZoom_ = std::clamp(animationZoom_ * std::pow(1.18f, io.MouseWheel), 6.0f, 6000.0f);
                animationScroll_ = anchor - (io.MousePos.x - keyX0) / animationZoom_;
            } else if (io.KeyShift || io.MouseWheelH != 0.0f) {
                animationScroll_ -= (io.MouseWheelH != 0.0f ? io.MouseWheelH : io.MouseWheel) * viewSpan() * 0.1f;
            } else {
                animationRowScroll_ -= io.MouseWheel * kRowHeight * 3.0f;
            }
            animationRowScroll_ = std::clamp(animationRowScroll_, 0.0f, std::max(0.0f, contentHeight - rowsHeight));
        }
        clampScroll();

        // Backdrop.
        draw->AddRectFilled(origin, {origin.x + size.x, origin.y + size.y}, theme::u32(theme::kGunmetal0));
        draw->AddRectFilled(origin, {origin.x + nameWidth, origin.y + size.y}, theme::u32(theme::kGunmetal1));
        draw->AddRectFilled(origin, {origin.x + size.x, rowsY0}, theme::u32(theme::kSteel2));
        draw->AddLine({origin.x, rowsY0}, {keyX1, rowsY0}, theme::u32(theme::kSeam));
        draw->AddLine({origin.x + nameWidth + kSplitterWidth * 0.5f, origin.y},
                      {origin.x + nameWidth + kSplitterWidth * 0.5f, origin.y + size.y}, theme::u32(theme::kSeam));

        // Track header: expand / collapse / fit.
        ImGui::SetCursorScreenPos({origin.x + 6.0f, origin.y + 2.0f});
        if (ImGui::SmallButton("Expand")) {
            if (skeleton != nullptr)
                for (const DopeRow &row : rows)
                    if (row.joint >= 0 && row.property < 0)
                        animationExpanded_.insert(static_cast<std::uint32_t>(row.joint));
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Collapse"))
            animationExpanded_.clear();
        ImGui::SameLine();
        if (ImGui::SmallButton("Fit")) {
            animationZoom_ = keyWidth / std::max(duration * 1.08f, 0.5f);
            animationScroll_ = 0.0f;
        }

        // Splitter between names and keys.
        ImGui::SetCursorScreenPos({origin.x + nameWidth, origin.y});
        ImGui::InvisibleButton("##animationSplit", {kSplitterWidth, size.y});
        if (ImGui::IsItemHovered() || ImGui::IsItemActive())
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (ImGui::IsItemActive())
            animationTrackWidth_ += io.MouseDelta.x;

        // Ruler and playhead scrubbing.
        ImGui::SetCursorScreenPos({keyX0, origin.y});
        ImGui::InvisibleButton("##animationRuler", {keyWidth, kRulerHeight});
        if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            animationTime_ = std::clamp(snapTime(xToTime(io.MousePos.x)), 0.0f, duration);
            animationPlaying_ = false;
        }
        if (ImGui::IsItemActivated())
            animationKeyboard_ = true;
        draw->PushClipRect({keyX0, origin.y}, {keyX1, origin.y + size.y - kBarHeight}, true);
        {
            const float pxPerFrame = animationZoom_ / fps;
            RulerStep step = kRulerSteps.back();
            for (const RulerStep &candidate : kRulerSteps) {
                if (static_cast<float>(candidate.major) * pxPerFrame >= 64.0f) {
                    step = candidate;
                    break;
                }
            }
            const int firstFrame = std::max(0, static_cast<int>(std::floor(animationScroll_ * fps)) - step.major);
            const int lastFrame = static_cast<int>(std::ceil((animationScroll_ + viewSpan()) * fps)) + step.major;
            const bool minorVisible = static_cast<float>(step.minor) * pxPerFrame >= 5.0f;
            for (int frame = firstFrame - firstFrame % step.minor; frame <= lastFrame; frame += step.minor) {
                const float x = std::round(timeToX(static_cast<float>(frame) / fps));
                const bool major = frame % step.major == 0;
                if (!major && !minorVisible)
                    continue;
                draw->AddLine({x, major ? origin.y + 6.0f : origin.y + 16.0f}, {x, rowsY0},
                              theme::u32(major ? theme::kCeramicFaint : theme::kSeam));
                if (major) {
                    draw->AddLine({x, rowsY0}, {x, rowsY1}, theme::u32(theme::withAlpha(theme::kSeam, 0.45f)));
                    draw->AddText({x + 4.0f, origin.y + 3.0f}, theme::u32(theme::kCeramicDim),
                                  animationTimecode(frame, animationFps_).c_str());
                }
            }
        }
        draw->PopClipRect();

        // Track rows: names on the left, key lane stripes on the right.
        draw->PushClipRect({origin.x, rowsY0}, {keyX1, rowsY1}, true);
        for (int index = firstRow; index <= lastRow && index >= 0; ++index) {
            const DopeRow &row = rows[static_cast<std::size_t>(index)];
            const float top = rowTop(index);
            const bool summary = row.property < 0;
            const bool selectedJoint = row.joint >= 0 && row.joint == animationJoint_;
            draw->AddRectFilled({origin.x, top}, {keyX1, top + kRowHeight},
                                theme::u32(summary ? theme::withAlpha(theme::kSteel2, 0.55f)
                                                   : (index % 2 == 0 ? theme::kGunmetal1 : theme::kGunmetal0)));
            if (selectedJoint)
                draw->AddRectFilled({origin.x, top}, {keyX1, top + kRowHeight}, theme::u32(theme::kAccentWash));
            draw->AddLine({origin.x, top + kRowHeight}, {keyX1, top + kRowHeight},
                          theme::u32(theme::withAlpha(theme::kSeam, 0.5f)));

            ImGui::PushID(index);
            ImGui::SetCursorScreenPos({origin.x, top});
            ImGui::PushClipRect({origin.x, rowsY0}, {origin.x + nameWidth, rowsY1}, true);
            if (ImGui::InvisibleButton("##row", {nameWidth, kRowHeight})) {
                if (row.joint >= 0)
                    animationJoint_ = row.joint;
                animationKeyboard_ = true;
            }
            ImGui::PopClipRect();
            const float arrowX = origin.x + 10.0f + static_cast<float>(row.depth) * 12.0f;
            const bool onArrow = summary && row.joint >= 0 && ImGui::IsItemClicked(ImGuiMouseButton_Left) &&
                                 io.MousePos.x < arrowX + 10.0f;
            if (summary && row.joint >= 0 && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                const auto joint = static_cast<std::uint32_t>(row.joint);
                if (!animationExpanded_.erase(joint))
                    animationExpanded_.insert(joint);
            } else if (onArrow) {
                const auto joint = static_cast<std::uint32_t>(row.joint);
                if (!animationExpanded_.erase(joint))
                    animationExpanded_.insert(joint);
            }
            ImGui::PopID();

            const ImU32 textColor = theme::u32(row.joint < 0 ? theme::kWarning
                                               : summary ? theme::kCeramic : theme::kCeramicDim);
            if (summary && row.joint >= 0) {
                const float cy = top + kRowHeight * 0.5f;
                if (row.expanded)
                    draw->AddTriangleFilled({arrowX - 4.0f, cy - 2.5f}, {arrowX + 4.0f, cy - 2.5f},
                                            {arrowX, cy + 3.5f}, theme::u32(theme::kCeramicDim));
                else
                    draw->AddTriangleFilled({arrowX - 2.5f, cy - 4.0f}, {arrowX - 2.5f, cy + 4.0f},
                                            {arrowX + 3.5f, cy}, theme::u32(theme::kCeramicDim));
            }
            const float textX = arrowX + (summary ? 10.0f : 2.0f);
            draw->AddText({textX, top + (kRowHeight - ImGui::GetTextLineHeight()) * 0.5f}, textColor,
                          summary ? row.target.c_str() : dopePropertyLabel(row.property));
        }
        draw->PopClipRect();

        // Key lane: collect glyphs first so hit testing and drawing agree.
        std::vector<DopeGlyph> glyphs;
        for (int index = firstRow; index <= lastRow && index >= 0; ++index) {
            const DopeRow &row = rows[static_cast<std::size_t>(index)];
            const auto found = channelsByTarget.find(row.target);
            if (found == channelsByTarget.end())
                continue;
            const float cy = rowTop(index) + kRowHeight * 0.5f;
            std::map<std::int64_t, std::size_t> byTick;
            for (std::size_t slot = 0; slot < 3; ++slot) {
                if (row.property >= 0 && static_cast<int>(slot) != row.property)
                    continue;
                const types::AnimationChannelData *channel = found->second[slot];
                if (channel == nullptr)
                    continue;
                for (const float time : channel->times) {
                    const float x = timeToX(time);
                    if (x < keyX0 - 8.0f || x > keyX1 + 8.0f)
                        continue;
                    const std::int64_t tick = animationKeyTick(time);
                    const auto [place, inserted] = byTick.try_emplace(tick, glyphs.size());
                    if (inserted) {
                        DopeGlyph glyph;
                        glyph.center = {x, cy};
                        glyph.row = index;
                        glyph.time = time;
                        glyph.interpolation = channel->interpolation;
                        glyphs.push_back(std::move(glyph));
                    }
                    glyphs[place->second].ids.push_back(animationKeyId(channel->target, channel->property, time));
                }
            }
        }
        for (DopeGlyph &glyph : glyphs)
            glyph.selected = std::all_of(glyph.ids.begin(), glyph.ids.end(),
                                         [&](const AnimationKeyId &id) { return animationKeySelection_.contains(id); });

        const bool mouseInLane = io.MousePos.x >= keyX0 && io.MousePos.x < keyX1 &&
                                 io.MousePos.y >= rowsY0 && io.MousePos.y < rowsY1;
        const DopeGlyph *hoveredGlyph = nullptr;
        if (mouseInLane && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
            float best = 8.0f;
            for (const DopeGlyph &glyph : glyphs) {
                const float distance = std::max(std::abs(glyph.center.x - io.MousePos.x),
                                                std::abs(glyph.center.y - io.MousePos.y));
                if (distance <= best) {
                    best = distance;
                    hoveredGlyph = &glyph;
                }
            }
        }
        const auto rowAtMouse = [&]() -> const DopeRow * {
            const int index = static_cast<int>(std::floor((io.MousePos.y - rowsY0 + animationRowScroll_) / kRowHeight));
            return index >= 0 && index < static_cast<int>(rows.size()) ? &rows[static_cast<std::size_t>(index)] : nullptr;
        };

        ImGui::PushClipRect({keyX0, rowsY0}, {keyX1, rowsY1}, true);
        ImGui::SetCursorScreenPos({keyX0, rowsY0});
        ImGui::InvisibleButton("##animationKeys", {keyWidth, rowsHeight},
                               ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
                               ImGuiButtonFlags_MouseButtonMiddle);
        const bool laneActivated = ImGui::IsItemActivated();
        const bool laneActive = ImGui::IsItemActive();
        const bool laneReleased = ImGui::IsItemDeactivated();
        ImGui::PopClipRect();
        if (laneActivated) {
            animationKeyboard_ = true;
            if (ImGui::IsMouseDown(ImGuiMouseButton_Middle)) {
                animationDrag_ = DopeDrag::Pan;
            } else if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                animationDragStartTime_ = xToTime(io.MousePos.x);
                animationDragMoved_ = false;
                if (hoveredGlyph != nullptr) {
                    const DopeRow &hitRow = rows[static_cast<std::size_t>(hoveredGlyph->row)];
                    if (hitRow.joint >= 0)
                        animationJoint_ = hitRow.joint;
                    if (io.KeyCtrl || io.KeyShift) {
                        for (const AnimationKeyId &id : hoveredGlyph->ids) {
                            if (hoveredGlyph->selected)
                                animationKeySelection_.erase(id);
                            else
                                animationKeySelection_.insert(id);
                        }
                        animationDrag_ = hoveredGlyph->selected ? DopeDrag::None : DopeDrag::Keys;
                    } else {
                        if (!hoveredGlyph->selected) {
                            animationKeySelection_.clear();
                            for (const AnimationKeyId &id : hoveredGlyph->ids)
                                animationKeySelection_.insert(id);
                        }
                        animationDrag_ = DopeDrag::Keys;
                    }
                    animationDragAnchor_ = hoveredGlyph->time;
                } else {
                    if (!io.KeyCtrl && !io.KeyShift)
                        animationKeySelection_.clear();
                    animationDrag_ = DopeDrag::Box;
                    animationBoxStart_ = io.MousePos;
                }
            } else if (ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
                if (hoveredGlyph != nullptr && !hoveredGlyph->selected) {
                    animationKeySelection_.clear();
                    for (const AnimationKeyId &id : hoveredGlyph->ids)
                        animationKeySelection_.insert(id);
                }
                const DopeRow *row = rowAtMouse();
                animationContextTarget_ = row != nullptr && row->joint >= 0 ? row->target : std::string{};
                animationContextProperty_ = row != nullptr ? row->property : -1;
                if (row != nullptr && row->joint >= 0)
                    animationJoint_ = row->joint;
                ImGui::OpenPopup("##animationKeyMenu");
            }
        }
        if (laneActive) {
            if (animationDrag_ == DopeDrag::Pan) {
                animationScroll_ -= io.MouseDelta.x / animationZoom_;
                animationRowScroll_ -= io.MouseDelta.y;
                animationRowScroll_ = std::clamp(animationRowScroll_, 0.0f, std::max(0.0f, contentHeight - rowsHeight));
                clampScroll();
            } else if (animationDrag_ == DopeDrag::Keys && editing && !animationKeySelection_.empty()) {
                if (!animationDragMoved_ && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f)) {
                    animationDragMoved_ = true;
                    pushAnimationHistory();
                    animationDragOrigin_ = animationDraft_;
                    animationDragSelection_ = animationKeySelection_;
                }
                if (animationDragMoved_) {
                    float earliest = std::numeric_limits<float>::max();
                    for (const AnimationKeyId &id : animationDragSelection_)
                        earliest = std::min(earliest, static_cast<float>(id.tick) / 10000.0f);
                    float delta = snapTime(animationDragAnchor_ + xToTime(io.MousePos.x) - animationDragStartTime_) -
                                  animationDragAnchor_;
                    delta = std::max(delta, -earliest);
                    MovedKeys moved = moveAnimationKeys(animationDragOrigin_, animationDragSelection_, delta);
                    animationDraft_ = std::move(moved.clip);
                    animationKeySelection_ = std::move(moved.selection);
                    animationDraftDirty_ = true;
                    refreshAnimationClip();
                }
            }
        }
        if (laneReleased) {
            if (animationDrag_ == DopeDrag::Box) {
                const float x0 = std::min(animationBoxStart_.x, io.MousePos.x);
                const float x1 = std::max(animationBoxStart_.x, io.MousePos.x);
                const float y0 = std::min(animationBoxStart_.y, io.MousePos.y);
                const float y1 = std::max(animationBoxStart_.y, io.MousePos.y);
                for (const DopeGlyph &glyph : glyphs)
                    if (glyph.center.x >= x0 - 4.0f && glyph.center.x <= x1 + 4.0f &&
                        glyph.center.y >= y0 - 4.0f && glyph.center.y <= y1 + 4.0f)
                        for (const AnimationKeyId &id : glyph.ids)
                            animationKeySelection_.insert(id);
            }
            if (animationDrag_ == DopeDrag::Keys && !animationDragMoved_ && hoveredGlyph != nullptr &&
                !io.KeyCtrl && !io.KeyShift) {
                // A plain click on one key of a group selects just that key.
                animationKeySelection_.clear();
                for (const AnimationKeyId &id : hoveredGlyph->ids)
                    animationKeySelection_.insert(id);
            }
            animationDrag_ = DopeDrag::None;
            animationDragMoved_ = false;
            animationDragSelection_.clear();
        }
        if (laneActive && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && hoveredGlyph == nullptr && editing) {
            if (const DopeRow *row = rowAtMouse(); row != nullptr && row->joint >= 0) {
                animationTime_ = std::clamp(snapTime(xToTime(io.MousePos.x)), 0.0f, duration);
                animationJoint_ = row->joint;
                keyJointAtPlayhead(static_cast<std::uint32_t>(row->joint), row->property);
            }
        }

        // Lane decorations, clipped to the key area.
        draw->PushClipRect({keyX0, rowsY0}, {keyX1, rowsY1}, true);
        {
            const float endX = timeToX(duration);
            if (endX < keyX1)
                draw->AddRectFilled({std::max(endX, keyX0), rowsY0}, {keyX1, rowsY1},
                                    theme::u32(theme::withAlpha(theme::kGunmetal0, 0.55f)));
            draw->AddLine({endX, rowsY0}, {endX, rowsY1}, theme::u32(theme::kCeramicFaint));
            for (const DopeGlyph &glyph : glyphs) {
                const bool hovered = &glyph == hoveredGlyph;
                const ImU32 fill = theme::u32(glyph.selected ? theme::kAccent
                                              : hovered ? theme::kCeramic : theme::kCeramicDim);
                drawDopeKeyGlyph(draw, glyph.center, glyph.interpolation, fill, theme::u32(theme::kGunmetal0),
                                 glyph.ids.size() > 1 ? 6.0f : 5.0f);
            }
            if (animationDrag_ == DopeDrag::Box && laneActive) {
                const ImVec2 a{std::min(animationBoxStart_.x, io.MousePos.x), std::min(animationBoxStart_.y, io.MousePos.y)};
                const ImVec2 b{std::max(animationBoxStart_.x, io.MousePos.x), std::max(animationBoxStart_.y, io.MousePos.y)};
                draw->AddRectFilled(a, b, theme::u32(theme::kAccentWash));
                draw->AddRect(a, b, theme::u32(theme::kAccent));
            }
        }
        draw->PopClipRect();

        // Playhead: a red line through ruler and lanes, with a flag on the ruler.
        if (animationPlaying_) {
            const float x = timeToX(animationTime_);
            if (x < keyX0 || x > keyX1) {
                animationScroll_ = animationTime_ - viewSpan() * 0.1f;
                clampScroll();
            }
        }
        {
            const float x = std::round(timeToX(animationTime_));
            draw->PushClipRect({keyX0 - 6.0f, origin.y}, {keyX1 + 6.0f, rowsY1}, true);
            draw->AddLine({x, origin.y + 14.0f}, {x, rowsY1}, theme::u32(theme::kError), 1.5f);
            draw->AddQuadFilled({x - 6.0f, origin.y + 4.0f}, {x + 6.0f, origin.y + 4.0f}, {x + 6.0f, origin.y + 14.0f},
                                {x - 6.0f, origin.y + 14.0f}, theme::u32(theme::kError));
            draw->AddTriangleFilled({x - 6.0f, origin.y + 14.0f}, {x + 6.0f, origin.y + 14.0f},
                                    {x, origin.y + 20.0f}, theme::u32(theme::kError));
            draw->PopClipRect();
        }

        // Scroll / zoom bar: the thumb is the visible slice of the timeline.
        {
            const float barY = origin.y + size.y - kBarHeight;
            draw->AddRectFilled({keyX0, barY}, {keyX1, barY + kBarHeight}, theme::u32(theme::kGunmetal1));
            const float total = extent();
            const float thumbX0 = keyX0 + animationScroll_ / total * keyWidth;
            const float thumbX1 = std::min(keyX1, thumbX0 + std::max(24.0f, viewSpan() / total * keyWidth));
            ImGui::SetCursorScreenPos({keyX0, barY});
            ImGui::InvisibleButton("##animationBar", {keyWidth, kBarHeight});
            if (ImGui::IsItemActivated() && (io.MousePos.x < thumbX0 || io.MousePos.x > thumbX1)) {
                animationScroll_ = (io.MousePos.x - keyX0) / keyWidth * total - viewSpan() * 0.5f;
                clampScroll();
            } else if (ImGui::IsItemActive()) {
                animationScroll_ += io.MouseDelta.x / keyWidth * total;
                clampScroll();
            }
            const bool grabbed = ImGui::IsItemActive() || ImGui::IsItemHovered();
            draw->AddRectFilled({keyX0 + animationScroll_ / total * keyWidth, barY + 3.0f},
                                {std::min(keyX1, keyX0 + animationScroll_ / total * keyWidth +
                                                     std::max(24.0f, viewSpan() / total * keyWidth)), barY + kBarHeight - 3.0f},
                                theme::u32(grabbed ? theme::kCeramicFaint : theme::kSeam), 3.0f);
            if (contentHeight > rowsHeight) {
                const float trackH = rowsHeight;
                const float thumbH = std::max(16.0f, trackH * rowsHeight / contentHeight);
                const float thumbY = rowsY0 + (trackH - thumbH) * (animationRowScroll_ / (contentHeight - rowsHeight));
                draw->AddRectFilled({keyX1 - 4.0f, thumbY}, {keyX1 - 1.0f, thumbY + thumbH},
                                    theme::u32(theme::withAlpha(theme::kCeramicFaint, 0.7f)), 2.0f);
            }
        }

        // Keyboard: only while the sheet has focus and nothing is being typed.
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows | ImGuiFocusedFlags_RootWindow) &&
            !io.WantTextInput) {
            animationKeyboard_ = true;
            if (ImGui::IsKeyPressed(ImGuiKey_Space, false) && editing && duration > 0.0f)
                animationPlaying_ = !animationPlaying_;
            if (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace))
                deleteSelectedKeys();
            const int stepFrames = io.KeyShift ? 10 : 1;
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
                animationTime_ = std::max(0.0f, std::round(animationTime_ * fps) / fps - static_cast<float>(stepFrames) / fps);
                animationPlaying_ = false;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
                animationTime_ = std::min(duration, std::round(animationTime_ * fps) / fps + static_cast<float>(stepFrames) / fps);
                animationPlaying_ = false;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Home)) {
                animationTime_ = 0.0f;
                animationPlaying_ = false;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_End)) {
                animationTime_ = duration;
                animationPlaying_ = false;
            }
        }

        if (ImGui::BeginPopup("##animationKeyMenu")) {
            const bool canKey = editing && skeleton != nullptr && !animationContextTarget_.empty();
            const auto contextJoint = skeleton != nullptr && !animationContextTarget_.empty()
                ? skeleton->findJoint(animationContextTarget_) : std::nullopt;
            if (ImGui::MenuItem("Add key at playhead", nullptr, false, canKey && contextJoint.has_value()))
                keyJointAtPlayhead(*contextJoint, animationContextProperty_);
            ImGui::Separator();
            if (ImGui::MenuItem("Copy keys", nullptr, false, !animationKeySelection_.empty()))
                copySelectedKeys();
            if (ImGui::MenuItem("Paste at playhead", nullptr, false, editing && !animationClipboard_.empty()))
                pasteKeys();
            if (ImGui::MenuItem("Duplicate at playhead", nullptr, false, editing && !animationKeySelection_.empty())) {
                copySelectedKeys();
                pasteKeys();
            }
            if (ImGui::MenuItem("Delete keys", "Del", false, editing && !animationKeySelection_.empty()))
                deleteSelectedKeys();
            ImGui::Separator();
            if (ImGui::BeginMenu("Interpolation", editing && !animationKeySelection_.empty())) {
                const types::AnimationInterpolation modes[] = {types::AnimationInterpolation::Step,
                                                               types::AnimationInterpolation::Linear,
                                                               types::AnimationInterpolation::CubicSpline};
                for (const types::AnimationInterpolation mode : modes) {
                    if (!ImGui::MenuItem(animationInterpolationLabel(mode)))
                        continue;
                    pushAnimationHistory();
                    std::set<std::pair<std::string, types::AnimationProperty>> touched;
                    for (const AnimationKeyId &id : animationKeySelection_)
                        touched.emplace(id.target, id.property);
                    for (const auto &[target, property] : touched)
                        setAnimationInterpolation(animationDraft_, target, property, mode);
                    refreshAnimationClip();
                }
                ImGui::EndMenu();
            }
            if (ImGui::IsItemHovered())
                ui::tooltip("Interpolation", "Applies to every track that has a selected key.");
            ImGui::Separator();
            if (ImGui::MenuItem("Select all keys")) {
                animationKeySelection_.clear();
                for (const types::AnimationChannelData &channel : animationDraft_.channels)
                    for (const float time : channel.times)
                        animationKeySelection_.insert(animationKeyId(channel.target, channel.property, time));
            }
            if (ImGui::MenuItem("Clear selection", nullptr, false, !animationKeySelection_.empty()))
                animationKeySelection_.clear();
            ImGui::EndPopup();
        }
        ImGui::EndChild();

        // ---- Pose ----------------------------------------------------------------
        if (poseBeside)
            ImGui::SameLine();
        ImGui::BeginChild("##animationPose", {poseBeside ? kPoseWidth : 0.0f, poseBeside ? 0.0f : kPoseHeight},
                          ImGuiChildFlags_Borders);
        if (skeleton == nullptr) {
            ImGui::TextDisabled("Choose a rig to pose and key joints.");
        } else if (animationJoint_ < 0) {
            ImGui::TextDisabled("This rig has no joints.");
        } else {
            const auto joint = static_cast<std::uint32_t>(animationJoint_);
            const std::string &target = skeleton->jointName(joint);
            engine::JointTransform current = poseAt(joint);

            const auto commit = [&](const types::AnimationProperty property, const glm::vec4 value) {
                animationPlaying_ = false;
                setAnimationKey(animationDraft_, *skeleton, target, property, animationTime_, value, newInterpolation());
                refreshAnimationClip();
            };
            const auto captureDrag = [&] {
                if (!animationEditBefore_.empty())
                    return;
                try {
                    animationEditBefore_ = engine::serializeAnimationDocument(animationDraft_);
                    animationEditPushed_ = false;
                } catch (const std::exception &) {
                }
            };
            const auto recordDrag = [&] {
                if (!animationEditBefore_.empty() && !animationEditPushed_) {
                    animationUndo_.push_back(animationEditBefore_);
                    if (animationUndo_.size() > 64)
                        animationUndo_.erase(animationUndo_.begin());
                    animationRedo_.clear();
                    animationEditPushed_ = true;
                }
                animationDraftDirty_ = true;
            };
            const auto endDrag = [&] {
                if (ImGui::IsItemDeactivated()) {
                    animationEditBefore_.clear();
                    animationEditPushed_ = false;
                }
            };
            const auto hasKey = [&](const types::AnimationProperty property) {
                const auto *channel = findAnimationChannel(animationDraft_, target, property);
                return channel != nullptr && animationChannelHasKey(*channel, animationTime_);
            };
            const auto deleteKey = [&](const types::AnimationProperty property) {
                const auto *channel = findAnimationChannel(animationDraft_, target, property);
                if (channel == nullptr)
                    return;
                const auto index = animationKeyIndexAt(*channel, animationTime_);
                if (!index)
                    return;
                pushAnimationHistory();
                (void)eraseAnimationKey(animationDraft_, target, property, *index);
                animationKeySelection_.clear();
                refreshAnimationClip();
            };

            ImGui::Text("%s", target.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("frame %d", static_cast<int>(std::lround(animationTime_ * fps)));
            ImGui::BeginDisabled(!editing);
            const float fieldWidth = std::max(80.0f, ImGui::GetContentRegionAvail().x - 100.0f);

            ImGui::PushID("animationTranslation");
            ImGui::TextDisabled("Position");
            float translation[3]{current.translation.x, current.translation.y, current.translation.z};
            ImGui::SetNextItemWidth(fieldWidth);
            const bool translationChanged = ImGui::DragFloat3("##translation", translation, 0.01f);
            if (ImGui::IsItemActivated())
                captureDrag();
            if (translationChanged) {
                current.translation = {translation[0], translation[1], translation[2]};
                commit(types::AnimationProperty::Translation, {current.translation, 0.0f});
                recordDrag();
            }
            endDrag();
            ImGui::SameLine();
            if (ImGui::SmallButton("Key")) {
                pushAnimationHistory();
                commit(types::AnimationProperty::Translation, {current.translation, 0.0f});
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!hasKey(types::AnimationProperty::Translation));
            if (ImGui::SmallButton("Del"))
                deleteKey(types::AnimationProperty::Translation);
            ImGui::EndDisabled();
            ImGui::PopID();

            ImGui::PushID("animationRotation");
            ImGui::TextDisabled("Rotation");
            glm::vec3 euler = glm::degrees(glm::eulerAngles(current.rotation));
            float rotation[3]{euler.x, euler.y, euler.z};
            ImGui::SetNextItemWidth(fieldWidth);
            const bool rotationChanged = ImGui::DragFloat3("##rotation", rotation, 0.5f, -360.0f, 360.0f, "%.1f°");
            if (ImGui::IsItemActivated())
                captureDrag();
            if (rotationChanged) {
                current.rotation = glm::quat{glm::radians(glm::vec3{rotation[0], rotation[1], rotation[2]})};
                commit(types::AnimationProperty::Rotation,
                       {current.rotation.x, current.rotation.y, current.rotation.z, current.rotation.w});
                recordDrag();
            }
            endDrag();
            ImGui::SameLine();
            if (ImGui::SmallButton("Key")) {
                pushAnimationHistory();
                commit(types::AnimationProperty::Rotation,
                       {current.rotation.x, current.rotation.y, current.rotation.z, current.rotation.w});
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!hasKey(types::AnimationProperty::Rotation));
            if (ImGui::SmallButton("Del"))
                deleteKey(types::AnimationProperty::Rotation);
            ImGui::EndDisabled();
            ImGui::PopID();

            ImGui::PushID("animationScale");
            ImGui::TextDisabled("Scale");
            float scale[3]{current.scale.x, current.scale.y, current.scale.z};
            ImGui::SetNextItemWidth(fieldWidth);
            const bool scaleChanged = ImGui::DragFloat3("##scale", scale, 0.01f, 0.001f, 100.0f);
            if (ImGui::IsItemActivated())
                captureDrag();
            if (scaleChanged) {
                current.scale = {scale[0], scale[1], scale[2]};
                commit(types::AnimationProperty::Scale, {current.scale, 0.0f});
                recordDrag();
            }
            endDrag();
            ImGui::SameLine();
            if (ImGui::SmallButton("Key")) {
                pushAnimationHistory();
                commit(types::AnimationProperty::Scale, {current.scale, 0.0f});
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!hasKey(types::AnimationProperty::Scale));
            if (ImGui::SmallButton("Del"))
                deleteKey(types::AnimationProperty::Scale);
            ImGui::EndDisabled();
            ImGui::PopID();

            if (ImGui::Button("Key pose"))
                keyJointAtPlayhead(joint, -1);
            ImGui::SameLine();
            if (ImGui::Button("Reset to rest")) {
                pushAnimationHistory();
                const engine::JointTransform &rest = skeleton->rest(joint);
                commit(types::AnimationProperty::Translation, {rest.translation, 0.0f});
                commit(types::AnimationProperty::Rotation, {rest.rotation.x, rest.rotation.y, rest.rotation.z, rest.rotation.w});
                commit(types::AnimationProperty::Scale, {rest.scale, 0.0f});
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled("Dragging a field keys the joint at the playhead.");
            if (!animationKeySelection_.empty())
                ImGui::TextDisabled("%zu key(s) selected", animationKeySelection_.size());
        }
        ImGui::EndChild();
    }

    void EditorApp::drawAnimation() {
        Panel &state = panel("animation");
        if (!state.visible)
            return;
        if (!ImGui::Begin("Animation", &state.visible)) {
            ImGui::End();
            return;
        }
        if (session_ == nullptr) {
            ImGui::TextDisabled("Open a project to author or preview animations.");
            ImGui::End();
            return;
        }

        // Sidecars are authored data; refresh often enough to pick up imports
        // without doing directory work every frame.
        const auto now = std::chrono::steady_clock::now();
        if (now >= animationAssetsNextScan_) {
            try {
                animationAssets_ = session_->assets().scan();
            } catch (const std::exception &) {
                // Keep the last good list; Asset Manager reports scan errors.
            }
            animationAssetsNextScan_ = now + std::chrono::seconds{1};
        }

        const bool authoringTab = animationWorkspace_ == AnimationWorkspace::Authoring;
        const bool importedTab = animationWorkspace_ == AnimationWorkspace::Imported;
        const bool motionTab = animationWorkspace_ == AnimationWorkspace::Motion;
        if (ImGui::RadioButton("Create / Edit", authoringTab)) {
            if (!authoringTab) {
                stopAnimationPreview();
                stopMotionPreview();
                animationWorkspace_ = AnimationWorkspace::Authoring;
                animationPlaying_ = false;
                animationTime_ = 0.0f;
                if (animationDraftOpen_) {
                    refreshAnimationClip();
                    animationRigPath_ = animationAuthorRigPath_;
                } else {
                    animationClip_.reset();
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Imported clips", importedTab)) {
            if (!importedTab) {
                stopAnimationPreview();
                stopMotionPreview();
                animationWorkspace_ = AnimationWorkspace::Imported;
                animationModelAsset_.clear();
                animationClip_.reset();
                animationClipIndex_ = -1;
                animationTime_ = 0.0f;
                animationPlaying_ = false;
            }
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Motion databases", motionTab)) {
            if (!motionTab) {
                stopAnimationPreview();
                animationWorkspace_ = AnimationWorkspace::Motion;
                animationPlaying_ = false;
            }
        }
        ImGui::Separator();
        if (animationWorkspace_ == AnimationWorkspace::Authoring) {
            drawAnimationAuthoring();
            ImGui::End();
            return;
        }
        if (animationWorkspace_ == AnimationWorkspace::Motion) {
            drawAnimationMotion();
            ImGui::End();
            return;
        }

        // Start with the model selected in Asset Manager, else the first
        // skinned rig in the scene. That makes the panel useful immediately.
        if (animationAsset_.empty()) {
            const auto selected = std::find_if(animationAssets_.begin(), animationAssets_.end(),
                [this](const engine::AssetRecord &record) {
                    return record.id == selectedAsset_ && record.type == "gltf";
                });
            if (selected != animationAssets_.end()) {
                animationAsset_ = selected->id;
            } else {
                for (Instance *instance : engine_.world().descendants()) {
                    const auto *part = dynamic_cast<const engine::MeshPartInstance *>(instance);
                    if (part == nullptr || !part->skinned() || part->meshAsset().empty())
                        continue;
                    animationAsset_ = part->meshAsset().substr(0, part->meshAsset().find('#'));
                    break;
                }
            }
        }

        const engine::AssetRecord *chosen = nullptr;
        for (const engine::AssetRecord &record : animationAssets_)
            if (record.id == animationAsset_)
                chosen = &record;
        const std::string chosenName = chosen != nullptr
            ? chosen->source.filename().string()
            : animationAsset_.empty() ? std::string{"Choose a model"} : std::string{"Missing asset"};
        ImGui::TextDisabled("Imported model");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##animationModel", chosenName.c_str())) {
            bool any = false;
            for (const engine::AssetRecord &record : animationAssets_) {
                if (record.type != "gltf")
                    continue;
                any = true;
                ImGui::PushID(record.id.c_str());
                if (ImGui::Selectable(record.source.filename().string().c_str(), record.id == animationAsset_))
                    openAnimationEditor(record.id, -1);
                ImGui::PopID();
            }
            if (!any)
                ImGui::TextDisabled("No glTF models imported yet.");
            ImGui::EndCombo();
        }

        // Load the selected file once. Clips come from the same import data
        // the Engine uses, so preview timing matches playback.
        if (!animationAsset_.empty() && animationModelAsset_ != animationAsset_) {
            const auto record = std::find_if(animationAssets_.begin(), animationAssets_.end(),
                [this](const engine::AssetRecord &candidate) { return candidate.id == animationAsset_; });
            if (record != animationAssets_.end()) {
                stopAnimationPreview();
                animationModelAsset_ = animationAsset_;
                animationModel_.reset();
                animationClip_.reset();
                animationClipIndex_ = -1;
                animationTime_ = 0.0f;
                animationPlaying_ = false;
                animationError_.clear();
                if (record->type != "gltf") {
                    animationError_ = "This asset is not an imported glTF model.";
                } else {
                    try {
                        animationModel_ = std::make_shared<types::VisualAssetBundle>(
                            assets::GltfImporter{}.load(session_->project().resolve(record->source)));
                    } catch (const std::exception &error) {
                        animationError_ = error.what();
                    }
                }
                if (animationModel_ && !animationModel_->animations.empty()) {
                    int index = animationRequestedClip_;
                    if (index < 0 || index >= static_cast<int>(animationModel_->animations.size()))
                        index = 0;
                    try {
                        animationClip_ = std::make_shared<const engine::AnimationClip>(
                            animationModel_->animations[static_cast<std::size_t>(index)]);
                        animationClipIndex_ = index;
                    } catch (const std::exception &error) {
                        animationError_ = error.what();
                    }
                }
                animationRequestedClip_ = -1;
            }
        }

        if (!animationError_.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kError));
            ImGui::TextWrapped("%s", animationError_.c_str());
            ImGui::PopStyleColor();
        }
        if (animationModel_ == nullptr) {
            ImGui::TextDisabled("Pick an imported glTF to inspect its clips and skins.");
            ImGui::End();
            return;
        }

        if (animationModel_->animations.empty()) {
            ImGui::Separator();
            ImGui::TextDisabled("This file has no animation clips; showing its rest pose.");
            ImGui::Checkbox("Show rig##animationNoClip", &animationShowRig_);
            drawModelPreview(*animationModel_, previewYaw_, previewPitch_, animationShowRig_);
            ImGui::End();
            return;
        }

        ImGui::Separator();
        ImGui::TextDisabled("Clips");
        for (std::size_t i = 0; i < animationModel_->animations.size(); ++i) {
            const types::AnimationClipData &data = animationModel_->animations[i];
            ImGui::PushID(static_cast<int>(i));
            const std::string label = data.name.empty() ? "Clip " + std::to_string(i) : data.name;
            if (ImGui::Selectable(label.c_str(), static_cast<int>(i) == animationClipIndex_) &&
                static_cast<int>(i) != animationClipIndex_) {
                stopAnimationPreview();
                animationTime_ = 0.0f;
                animationPlaying_ = false;
                try {
                    animationClip_ = std::make_shared<const engine::AnimationClip>(data);
                    animationClipIndex_ = static_cast<int>(i);
                    animationError_.clear();
                } catch (const std::exception &error) {
                    animationClip_.reset();
                    animationClipIndex_ = -1;
                    animationError_ = error.what();
                }
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%.2f s, %zu channels", data.duration, data.channels.size());
            ImGui::PopID();
        }
        if (animationClip_ == nullptr) {
            ImGui::End();
            return;
        }

        ImGui::Separator();
        ImGui::Text("%s", animationClip_->name().c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%.2f s, %zu targets", animationClip_->length(), animationClip_->targets().size());
        ImGui::Checkbox("Show rig##animationClip", &animationShowRig_);
        drawModelPreview(*animationModel_, previewYaw_, previewPitch_, animationShowRig_,
                         animationClip_.get(), animationTime_);

        const float length = animationClip_->length();
        if (length > 0.0f) {
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::SliderFloat("##animationTime", &animationTime_, 0.0f, length, "%.3f s"))
                animationTime_ = std::clamp(animationTime_, 0.0f, length);
        } else {
            ImGui::TextDisabled("Single-pose clip");
        }
        if (ImGui::Button(animationPlaying_ ? "Pause" : "Play"))
            animationPlaying_ = !animationPlaying_;
        ImGui::SameLine();
        if (ImGui::Button("Restart")) {
            animationTime_ = 0.0f;
            animationPlaying_ = length > 0.0f;
        }
        ImGui::SameLine();
        ImGui::Checkbox("Loop", &animationLoop_);
        ImGui::SameLine();
        if (ImGui::SmallButton("Stop")) {
            animationTime_ = 0.0f;
            animationPlaying_ = false;
        }
        ImGui::SetNextItemWidth(120.0f);
        ImGui::DragFloat("Speed", &animationSpeed_, 0.01f, -3.0f, 3.0f, "%.2fx");

        ImGui::Separator();
        ImGui::TextDisabled("Preview on a scene rig");
        if (session_->mode() != PlayMode::Edit)
            ImGui::TextDisabled("Rig preview is available in Edit mode. Play and Run use the game's Animators.");

        struct RigMatch {
            engine::MeshPartInstance *rig{};
            std::size_t matched{};
        };
        std::vector<RigMatch> matches;
        for (Instance *instance : engine_.world().descendants()) {
            auto *part = dynamic_cast<engine::MeshPartInstance *>(instance);
            if (part == nullptr || !part->skinned())
                continue;
            std::size_t matched = 0;
            for (const engine::AnimationClip::Target &target : animationClip_->targets())
                if (part->skin()->skeleton->findJoint(target.name))
                    ++matched;
            matches.push_back({part, matched});
        }
        std::sort(matches.begin(), matches.end(), [](const RigMatch &a, const RigMatch &b) {
            if (a.matched != b.matched)
                return a.matched > b.matched;
            return a.rig->name() < b.rig->name();
        });
        engine::MeshPartInstance *activeRig = animationRigPath_.empty() ? nullptr
            : dynamic_cast<engine::MeshPartInstance *>(resolvePath(engine_.world(), animationRigPath_));
        if (matches.empty()) {
            ImGui::TextDisabled("No skinned MeshParts in this scene. Place the model first.");
        } else {
            bool shownSupported = false;
            for (const RigMatch &match : matches) {
                if (match.matched == 0 && !animationShowIncompatible_)
                    continue;
                shownSupported = shownSupported || match.matched > 0;
                ImGui::PushID(match.rig);
                if (ImGui::Selectable(fullName(*match.rig).c_str(), match.rig == activeRig))
                    session_->select(match.rig);
                ImGui::SameLine();
                ImGui::TextDisabled("%zu/%zu joints", match.matched, animationClip_->targets().size());
                ImGui::SameLine();
                ImGui::BeginDisabled(match.matched == 0 || session_->mode() != PlayMode::Edit);
                if (ImGui::SmallButton(match.rig == activeRig ? "Restart" : "Preview")) {
                    stopAnimationPreview();
                    session_->select(match.rig);
                    animationRigPath_ = pathOf(*match.rig);
                    animationTime_ = 0.0f;
                    animationPlaying_ = length > 0.0f;
                }
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            if (!shownSupported && !animationShowIncompatible_)
                ImGui::TextDisabled("No rig in this scene has the clip's joint names.");
            ImGui::Checkbox("Show unsupported rigs", &animationShowIncompatible_);
        }
        if (activeRig != nullptr) {
            ImGui::Separator();
            ImGui::Text("Previewing on %s", fullName(*activeRig).c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Stop preview"))
                stopAnimationPreview();
            ImGui::TextDisabled("Edit-mode preview only. Joints return to rest when stopped; the scene is unchanged.");
            if (ImGui::TreeNode("Clip targets without a joint on this rig")) {
                for (const engine::AnimationClip::Target &target : animationClip_->targets())
                    if (!activeRig->skin()->skeleton->findJoint(target.name))
                        ImGui::BulletText("%s", target.name.c_str());
                ImGui::TreePop();
            }
        }
        ImGui::End();
    }

    // ---- Asset Manager (E2) ---------------------------------------------------------

    void EditorApp::importAssets(const std::vector<fs::path> &files) {
        if (!session_)
            return;
        const fs::path destination = session_->project().resolve("assets/source");
        std::error_code error;
        fs::create_directories(destination, error);
        for (const fs::path &file : files) {
            fs::path target = destination / file.filename();
            for (int n = 2; fs::exists(target, error); ++n)
                target = destination / (file.stem().string() + "_" + std::to_string(n) + file.extension().string());
            fs::copy_file(file, target, error);
            if (error) {
                log_.error(LogSource::Assets, "Cannot import " + file.filename().string() + ": " + error.message());
                continue;
            }
            // glTF buffers and textures live beside the .gltf; bring them along.
            if (file.extension() == ".gltf" || file.extension() == ".obj")
                for (const auto &sibling : fs::directory_iterator(file.parent_path(), error)) {
                    const std::string extension = sibling.path().extension().string();
                    if (sibling.path() != file && sibling.path().stem() == file.stem() &&
                        (extension == ".bin" || extension == ".mtl"))
                        fs::copy_file(sibling.path(), target.parent_path() / sibling.path().filename(),
                                      fs::copy_options::skip_existing, error);
                }
            try {
                const auto record = session_->assets().registerSource(
                    target.lexically_relative(session_->project().manifest.parent_path()));
                nextAssetScan_ = {};
                log_.info(LogSource::Assets, "Imported " + record.source.generic_string() + " as " + record.id);
            } catch (const std::exception &failure) {
                log_.error(LogSource::Assets, "Cannot register " + target.filename().string() + ": " + failure.what());
            }
        }
    }

    void EditorApp::drawAssetManager() {
        Panel &state = panel("assets");
        if (!state.visible)
            return;
        if (!ImGui::Begin("Asset Manager", &state.visible)) {
            ImGui::End();
            return;
        }
        if (ImGui::SmallButton("Import...")) commands_.run("assets.import");
        ImGui::SameLine();
        if (ImGui::SmallButton("New Script...")) commands_.run("script.new");
        ImGui::SameLine();
        ImGui::BeginDisabled(animationDraftOpen_);
        if (ImGui::SmallButton("New Animation")) startNewAnimation();
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled) &&
            animationDraftOpen_)
            ui::tooltip("Animation editor", "Close the open clip before starting another.");
        ImGui::SameLine();
        if (ImGui::SmallButton("Asset guide"))
            openDocumentationTopic("assets");
        ui::filterField("##assetFilter", assetFilter_, "Filter assets");

        ImGui::BeginChild("##assets");
        ui::sectionLabel("src");
        for (const fs::path &file : session_->scriptFiles()) {
            const std::string name = session_->sourceName(file);
            if (!ui::matchesFilter(name, assetFilter_))
                continue;
            ImGui::PushID(name.c_str());
            ui::icon(Icon::Script);
            ImGui::SameLine();
            if (ImGui::Selectable(name.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick) &&
                ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                session_->openScript(file);
            ImGui::PopID();
        }

        ImGui::Dummy({1.0f, 6.0f});
        ui::sectionLabel("assets");
        const auto now = std::chrono::steady_clock::now();
        if (assetScan_.valid() && assetScan_.wait_for(std::chrono::seconds{0}) == std::future_status::ready) {
            try {
                assetRecords_ = assetScan_.get();
                assetScanError_.clear();
                assetScanComplete_ = true;
            } catch (const std::exception &error) {
                assetScanError_ = error.what();
            }
        }
        if (!assetScan_.valid() && now >= nextAssetScan_) {
            const engine::Project project = session_->project();
            assetScan_ = std::async(std::launch::async, [project] { return engine::AssetDatabase{project}.scan(); });
            nextAssetScan_ = now + std::chrono::seconds{1};
        }
        const auto &records = assetRecords_;
        if (!assetScanError_.empty()) {
            ui::icon(Icon::Error, theme::kError);
            ImGui::SameLine();
            ImGui::TextWrapped("%s", assetScanError_.c_str());
        }
        if (!assetScanComplete_ && assetScanError_.empty())
            ImGui::TextDisabled("Scanning assets...");
        else if (records.empty() && assetScanError_.empty())
            ImGui::TextDisabled("No assets yet. Import models, images, audio, fonts, animations, or motion databases.");
        if (assetScanComplete_ && assetScanError_.empty() && !selectedAsset_.empty() &&
            std::none_of(records.begin(), records.end(), [&](const auto &asset) { return asset.id == selectedAsset_; })) {
            if (previewAudio_) previewAudio_->stopAll();
            selectedAsset_.clear();
            previewAsset_.clear();
            previewModel_.reset();
            previewImage_.reset();
        }

        for (const auto &record : records) {
            const std::string name = record.source.filename().string();
            if (!ui::matchesFilter(name, assetFilter_) && !ui::matchesFilter(record.id, assetFilter_))
                continue;
            ImGui::PushID(record.id.c_str());
            ui::icon(iconForAsset(record.type), theme::kCeramicDim);
            ImGui::SameLine();
            if (ImGui::Selectable(name.c_str(), selectedAsset_ == record.id)) {
                if (selectedAsset_ != record.id && previewAudio_) previewAudio_->stopAll();
                selectedAsset_ = record.id;
            }
            // Models drag into the viewport to become MeshParts (E2).
            if ((record.type == "gltf" || record.type == "obj") && ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload(kAssetPayload, record.id.c_str(), record.id.size() + 1);
                ImGui::Text("Place %s", name.c_str());
                ImGui::EndDragDropSource();
            }
            ImGui::PopID();
        }

        // Details of the selected asset: stable ID, source, references.
        for (const auto &record : records) {
            if (record.id != selectedAsset_)
                continue;
            ImGui::Separator();
            ui::sectionLabel("Asset");
            ImGui::TextDisabled("ID");
            ImGui::SameLine();
            ImGui::TextUnformatted(record.id.c_str());
            ImGui::TextDisabled("Source");
            ImGui::SameLine();
            ImGui::TextUnformatted(record.source.generic_string().c_str());
            ImGui::TextDisabled("Type");
            ImGui::SameLine();
            ImGui::TextUnformatted(record.type.c_str());
            ImGui::TextDisabled("Hash");
            ImGui::SameLine();
            ImGui::TextUnformatted(record.contentHash.c_str());
            std::size_t references = 0;
            for (const Instance *instance : engine_.world().descendants())
                if (const auto *part = dynamic_cast<const engine::MeshPartInstance *>(instance))
                    if (part->meshAsset() == record.id || part->meshAsset().starts_with(record.id + "#"))
                        ++references;
            // Preview (E2): images decoded and uploaded, models summarised.
            if (previewAsset_ != record.id) {
                previewAsset_ = record.id;
                previewImage_.reset();
                previewModel_.reset();
                previewSummary_.clear();
                const fs::path source = session_->project().resolve(record.source);
                try {
                    if (record.type == "image") {
                        std::ifstream file{source, std::ios::binary};
                        const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>{file}, {}};
                        const auto image = assets::decodeImage(source.filename().string(), "", bytes);
                        previewImage_ = ui_.createImage(image.rgbaPixels.data(), static_cast<int>(image.width),
                                                        static_cast<int>(image.height));
                        previewSummary_ = std::to_string(image.width) + " x " + std::to_string(image.height) + " px";
                    } else if (record.type == "gltf" || record.type == "obj") {
                        previewModel_ = std::make_shared<types::VisualAssetBundle>(record.type == "gltf"
                            ? assets::GltfImporter{}.load(source) : assets::ObjImporter{}.load(source));
                        const auto &bundle = *previewModel_;
                        std::size_t vertices = 0;
                        std::size_t triangles = 0;
                        for (const auto &mesh : bundle.meshes) {
                            vertices += mesh.vertices.size();
                            triangles += mesh.indices.size() / 3;
                        }
                        previewSummary_ = std::to_string(bundle.meshes.size()) + " mesh(es), " +
                                          std::to_string(vertices) + " vertices, " + std::to_string(triangles) +
                                          " triangles, " + std::to_string(bundle.materials.size()) + " material(s), " +
                                          std::to_string(bundle.skins.size()) + " rig(s), " +
                                          std::to_string(bundle.animations.size()) + " animation(s)";
                    } else if (record.type == "audio") {
                        const std::string bytes = engine::scene::readFile(source);
                        const auto info = engine::audio::probe(bytes);
                        previewSummary_ = std::to_string(info.channels) + " channel(s), " +
                                          std::to_string(info.sampleRate) + " Hz";
                        if (info.frames && info.sampleRate)
                            previewSummary_ += ", " + std::to_string(static_cast<double>(info.frames) / info.sampleRate) + " s";
                    } else if (record.type == "font") {
                        session_->assets().inspect(record);
                        previewSummary_ = "Valid font";
                    } else if (record.type == "animation") {
                        const auto clip = engine::parseAnimationDocument(engine::scene::readFile(source));
                        previewSummary_ = "Authored clip: " + clip.name + ", " +
                                          std::to_string(clip.duration) + " s, " +
                                          std::to_string(clip.channels.size()) + " channel(s), " +
                                          std::to_string(clip.rest.size()) + " rest pose(s)";
                    } else if (record.type == "motion") {
                        const engine::MotionDatabase database = engine::MotionDatabase::parse(
                            engine::scene::readFile(source));
                        previewSummary_ = "Motion database: " + std::to_string(database.jointCount()) +
                                          " joints, " + std::to_string(database.frameCount()) + " frames at " +
                                          std::to_string(database.frameTime() > 0.0f ? 1.0f / database.frameTime() : 0.0f) +
                                          " fps, " + std::to_string(database.ranges().size()) + " range(s)";
                    } else {
                        previewSummary_ = "No preview available for this asset type.";
                    }
                } catch (const std::exception &error) {
                    previewSummary_ = std::string{"Cannot preview: "} + error.what();
                }
            }
            if (previewImage_) {
                const float width = std::min(ImGui::GetContentRegionAvail().x, 256.0f);
                const float height = width * static_cast<float>(previewImage_->height) /
                                     static_cast<float>(std::max(1, previewImage_->width));
                ImGui::Image(previewImage_->ref(), {width, height});
            }
            if (!previewSummary_.empty())
                ImGui::TextDisabled("%s", previewSummary_.c_str());
            if (previewModel_) {
                ImGui::Checkbox("Show rig", &previewRig_);
                ImGui::TextDisabled("Drag to rotate. Wireframe and rig use the imported rest pose.");
                drawModelPreview(*previewModel_, previewYaw_, previewPitch_, previewRig_);
                for (const auto &skin : previewModel_->skins) {
                    ImGui::PushID(&skin);
                    if (ImGui::TreeNode(skin.name.c_str(), "%s (%zu joints)", skin.name.c_str(), skin.joints.size())) {
                        for (const auto &joint : skin.joints) {
                            const char *parent = joint.parent && *joint.parent < skin.joints.size()
                                ? skin.joints[*joint.parent].name.c_str() : "root";
                            ImGui::BulletText("%s  (parent: %s)", joint.name.c_str(), parent);
                        }
                        ImGui::TreePop();
                    }
                    ImGui::PopID();
                }
                for (std::size_t clipIndex = 0; clipIndex < previewModel_->animations.size(); ++clipIndex) {
                    const auto &clip = previewModel_->animations[clipIndex];
                    ImGui::PushID(static_cast<int>(clipIndex));
                    ImGui::BulletText("%s: %.2f s, %zu channels", clip.name.c_str(), clip.duration, clip.channels.size());
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Animate"))
                        openAnimationEditor(record.id, static_cast<int>(clipIndex));
                    ImGui::PopID();
                }
            }
            if (record.type == "animation") {
                if (ImGui::Button("Edit animation"))
                    openAnimationAsset(record.id);
                ImGui::SameLine();
                ImGui::TextDisabled("Opens this clip in Create / Edit.");
            }
            if (record.type == "motion") {
                if (ImGui::Button("View / edit motion database"))
                    openMotionAsset(record.id);
                ImGui::SameLine();
                ImGui::TextDisabled("Browse ranges, preview, and import animations.");
            }
            if (record.type == "audio") {
                if (ImGui::Button("Play preview")) {
                    if (!previewAudio_) {
                        previewAudioWorld_ = std::make_unique<engine::World>();
                        previewAudio_ = std::make_unique<engine::AudioService>(*previewAudioWorld_, engine::AudioConfig{
                            .backend = options_.hidden ? engine::AudioBackend::Null : engine::AudioBackend::Auto});
                        previewAudio_->setAssetProvider(engine::audio::fileProvider([this](std::string_view id) -> std::optional<fs::path> {
                            const auto asset = session_->assets().find(id);
                            return asset ? std::optional<fs::path>{session_->project().resolve(asset->source)} : std::nullopt;
                        }));
                    }
                    previewAudio_->stopAll();
                    if (!previewAudio_->playOneShot(record.id, {.affectedByTimeScale = false}))
                        log_.error(LogSource::Assets, "Cannot preview audio: " + record.source.filename().string());
                }
                ImGui::SameLine();
                if (ImGui::Button("Stop preview") && previewAudio_) previewAudio_->stopAll();
                if (previewAudio_ && !previewAudio_->deviceAvailable())
                    ImGui::TextDisabled("No audio output device available.");
            }
            ImGui::TextDisabled("Used by");
            ImGui::SameLine();
            ImGui::Text("%zu MeshPart%s in this scene", references, references == 1 ? "" : "s");
            if (ImGui::Button("Reimport")) {
                try {
                    session_->assets().inspect(record);
                    if (previewAudio_) {
                        previewAudio_->stopAll();
                        previewAudio_->forgetAssets();
                    }
                    previewAsset_.clear();
                    nextAssetScan_ = {};
                    if (record.type == "gltf" || record.type == "obj") {
                        const std::size_t updated = engine_.reloadMeshAsset(record.id);
                        log_.info(LogSource::Assets, "Reimported " + record.source.filename().string() + " (" +
                                  std::to_string(updated) + " MeshParts updated, same ID " + record.id + ")");
                    } else {
                        log_.info(LogSource::Assets, "Revalidated " + record.source.filename().string() +
                                  " (same ID " + record.id + ")");
                    }
                } catch (const std::exception &error) {
                    log_.error(LogSource::Assets, "Reimport failed: " + std::string{error.what()});
                }
            }
            ImGui::SameLine();
            if ((record.type == "gltf" || record.type == "obj") && ImGui::Button("Place in Scene"))
                session_->insertMeshAsset(record.id, session_->camera.position + session_->camera.forward() * 10.0f);
        }
        ImGui::EndChild();
        ImGui::End();
    }

    // ---- Output (E3) -----------------------------------------------------------------

    void EditorApp::drawOutput() {
        Panel &state = panel("output");
        if (!state.visible)
            return;
        if (!ImGui::Begin("Output", &state.visible)) {
            ImGui::End();
            return;
        }
        if (ImGui::SmallButton("Clear"))
            log_.clear();
        ImGui::SameLine();
        const struct { LogLevel level; const char *label; theme::Color color; } toggles[]{
            {LogLevel::Info, "Info", theme::kInfo},
            {LogLevel::Warning, "Warnings", theme::kWarning},
            {LogLevel::Error, "Errors", theme::kError},
        };
        for (const auto &toggle : toggles) {
            bool &shown = outputShow_[static_cast<int>(toggle.level)];
            const std::string label = std::string{toggle.label} + " " + std::to_string(log_.count(toggle.level));
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(shown ? toggle.color : theme::kCeramicFaint));
            if (ImGui::SmallButton(label.c_str()))
                shown = !shown;
            ImGui::PopStyleColor();
            ImGui::SameLine();
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        ui::filterField("##outputFilter", outputFilter_, "Filter output");

        ImGui::BeginChild("##log", {0.0f, 0.0f}, ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
        ImGui::PushFont(ui_.monoFont(), 0.0f);
        const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.0f;
        std::vector<const LogEntry *> visible;
        for (const LogEntry &entry : log_.entries())
            if (outputShow_[static_cast<int>(entry.level)] && ui::matchesFilter(entry.message, outputFilter_))
                visible.push_back(&entry);
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(visible.size()));
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const LogEntry &entry = *visible[static_cast<std::size_t>(row)];
                ImGui::PushID(row);
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::Text("%7.2f", entry.time);
                ImGui::PopStyleColor();
                ImGui::SameLine();
                const Icon icon = entry.level == LogLevel::Error ? Icon::Error
                    : entry.level == LogLevel::Warning ? Icon::Warning : Icon::Info;
                const theme::Color color = entry.level == LogLevel::Error ? theme::kError
                    : entry.level == LogLevel::Warning ? theme::kWarning : theme::kCeramicFaint;
                ui::icon(icon, color);
                ImGui::SameLine();
                if (!entry.file.empty()) {
                    // Clickable source location (E3).
                    const std::string link = entry.file + ":" + std::to_string(entry.line);
                    ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kAccent));
                    ImGui::TextUnformatted(link.c_str());
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        const ImVec2 min = ImGui::GetItemRectMin();
                        const ImVec2 max = ImGui::GetItemRectMax();
                        ImGui::GetWindowDrawList()->AddLine({min.x, max.y}, {max.x, max.y}, theme::u32(theme::kAccent));
                    }
                    if (ImGui::IsItemClicked() && !session_->openSourceReference(entry.file, entry.line))
                        log_.warning(LogSource::Editor, "Cannot find " + entry.file + " in this project");
                    ImGui::SameLine();
                }
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(entry.level == LogLevel::Error ? theme::kError
                                                                 : entry.level == LogLevel::Warning ? theme::kWarning
                                                                 : theme::kCeramic));
                ImGui::TextUnformatted(entry.message.c_str());
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
        }
        if (log_.revision() != outputSeenRevision_ && atBottom)
            ImGui::SetScrollHereY(1.0f);
        outputSeenRevision_ = log_.revision();
        ImGui::PopFont();
        ImGui::EndChild();
        ImGui::End();
    }

    // ---- Documentation (F1) ---------------------------------------------------

    void EditorApp::drawDocumentation() {
        Panel &state = panel("documentation");
        if (!state.visible)
            return;
        if (documentationState_.focus) {
            ImGui::SetNextWindowFocus();
            documentationState_.focus = false;
        }
        if (!ImGui::Begin("Documentation", &state.visible)) {
            ImGui::End();
            return;
        }
        york::editor::drawDocumentation(docs_, documentationState_, ui_.monoFont(), ui_.boldFont());
        ImGui::End();
    }

    void EditorApp::showDocumentation() {
        Panel &state = panel("documentation");
        state.visible = true;
        documentationState_.focus = true;
        persistPanels();
    }

    void EditorApp::openDocumentationTopic(const std::string &id) {
        showDocumentation();
        documentationState_.openTopic(id);
    }

    void EditorApp::openDocumentationClass(const std::string &className) {
        showDocumentation();
        if (docs_.findClass(className) != nullptr) {
            documentationState_.openClass(className);
            return;
        }
        if (className == "Terrain" || className == "Forest" || className == "Grass")
            documentationState_.openTopic("landscape");
        else if (className == "Sky" || className == "Atmosphere" || className == "Clouds" || className == "Observer")
            documentationState_.openTopic("rendering");
        else
            documentationState_.openTopic("scene-model");
    }

    void EditorApp::openDocumentation() {
        showDocumentation();
        if (session_ != nullptr) {
            if (engine::Instance *primary = session_->primarySelection()) {
                openDocumentationClass(
                    std::string{engine::reflection::Registry::instance().className(*primary)});
                return;
            }
        }
        if (focusedScript_ != nullptr) {
            documentationState_.openTopic("scripting-runtime");
            return;
        }
        documentationState_.openTopic("welcome");
    }
}
