#include "editor/editor_app.hxx"

#include <algorithm>
#include <cmath>
#include <limits>

#include <ImGuizmo.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/matrix_decompose.hpp>

#include "engine/core/positional_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/constraint.hxx"
#include "engine/physics/instances/physical_instance.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/base_part.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/light_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/ui/ui_service.hxx"
#include "ui/theme.hxx"
#include "ui/widgets.hxx"

namespace york::editor {
    using engine::Instance;
    using engine::reflection::PropertyValue;
    namespace theme = ui::theme;

    namespace {
        constexpr const char *kAssetPayload = "YORK_ASSET";

        // Projects world points into the viewport rectangle. Segments are
        // clipped against the near side so lines behind the camera don't
        // smear across the screen.
        struct Projector {
            glm::mat4 viewProjection;
            ImVec2 origin;
            ImVec2 size;

            [[nodiscard]] ImVec2 toScreen(const glm::vec4 clip) const {
                const glm::vec3 ndc = glm::vec3{clip} / clip.w;
                return {origin.x + (ndc.x * 0.5f + 0.5f) * size.x, origin.y + (0.5f - ndc.y * 0.5f) * size.y};
            }

            [[nodiscard]] bool point(const glm::vec3 world, ImVec2 &out) const {
                const glm::vec4 clip = viewProjection * glm::vec4{world, 1.0f};
                if (clip.w <= 0.01f)
                    return false;
                out = toScreen(clip);
                return true;
            }

            void line(ImDrawList *list, const glm::vec3 a, const glm::vec3 b, const ImU32 color,
                      const float thickness = 1.0f) const {
                glm::vec4 ca = viewProjection * glm::vec4{a, 1.0f};
                glm::vec4 cb = viewProjection * glm::vec4{b, 1.0f};
                constexpr float nearW = 0.01f;
                if (ca.w <= nearW && cb.w <= nearW)
                    return;
                if (ca.w <= nearW) ca = glm::mix(ca, cb, (nearW - ca.w) / (cb.w - ca.w));
                if (cb.w <= nearW) cb = glm::mix(cb, ca, (nearW - cb.w) / (ca.w - cb.w));
                list->AddLine(toScreen(ca), toScreen(cb), color, thickness);
            }

            void box(ImDrawList *list, const glm::mat4 &transform, const glm::vec3 half, const ImU32 color,
                     const float thickness = 1.0f) const {
                glm::vec3 corners[8];
                for (int i = 0; i < 8; ++i)
                    corners[i] = glm::vec3{transform * glm::vec4{(i & 1) ? half.x : -half.x, (i & 2) ? half.y : -half.y,
                                                                 (i & 4) ? half.z : -half.z, 1.0f}};
                constexpr int edges[12][2]{{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
                                           {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                for (const auto &edge : edges)
                    line(list, corners[edge[0]], corners[edge[1]], color, thickness);
            }

            void circle(ImDrawList *list, const glm::mat4 &transform, const float radius, const int axis,
                        const ImU32 color, const glm::vec3 offset = {}) const {
                constexpr int segments = 24;
                glm::vec3 previous{};
                for (int i = 0; i <= segments; ++i) {
                    const float angle = 6.2831853f * static_cast<float>(i) / segments;
                    glm::vec3 local{};
                    const float c = std::cos(angle) * radius;
                    const float s = std::sin(angle) * radius;
                    if (axis == 0) local = {0.0f, c, s};
                    else if (axis == 1) local = {c, 0.0f, s};
                    else local = {c, s, 0.0f};
                    const glm::vec3 point{transform * glm::vec4{local + offset, 1.0f}};
                    if (i > 0)
                        line(list, previous, point, color);
                    previous = point;
                }
            }
        };

        [[nodiscard]] glm::mat4 matrixOf(const engine::PFrame &frame) {
            return frame.matrix();
        }

        // Ray / oriented box, returns the entry distance.
        [[nodiscard]] std::optional<float> rayBox(const glm::vec3 origin, const glm::vec3 direction,
                                                  const engine::PFrame &frame, const glm::vec3 half) {
            const glm::quat inverse = glm::inverse(frame.rotation);
            const glm::vec3 o = inverse * (origin - frame.position);
            const glm::vec3 d = inverse * direction;
            float near = -std::numeric_limits<float>::infinity();
            float far = std::numeric_limits<float>::infinity();
            for (int axis = 0; axis < 3; ++axis) {
                if (std::abs(d[axis]) < 1.0e-8f) {
                    if (o[axis] < -half[axis] || o[axis] > half[axis])
                        return std::nullopt;
                    continue;
                }
                float t0 = (-half[axis] - o[axis]) / d[axis];
                float t1 = (half[axis] - o[axis]) / d[axis];
                if (t0 > t1) std::swap(t0, t1);
                near = std::max(near, t0);
                far = std::min(far, t1);
                if (near > far)
                    return std::nullopt;
            }
            if (far < 0.0f)
                return std::nullopt;
            return std::max(near, 0.0f);
        }

        [[nodiscard]] std::optional<float> raySphere(const glm::vec3 origin, const glm::vec3 direction,
                                                     const glm::vec3 center, const float radius) {
            const glm::vec3 offset = origin - center;
            const float b = glm::dot(offset, direction);
            const float c = glm::dot(offset, offset) - radius * radius;
            const float discriminant = b * b - c;
            if (discriminant < 0.0f)
                return std::nullopt;
            const float t = -b - std::sqrt(discriminant);
            if (t < 0.0f)
                return std::nullopt;
            return t;
        }

        // Small world-space marker size that stays readable at any distance.
        [[nodiscard]] float markerSize(const glm::vec3 point, const glm::vec3 eye) {
            return std::max(0.08f, glm::length(point - eye) * 0.02f);
        }
    }

    // ---- camera -----------------------------------------------------------------

    void EditorApp::updateEditCamera(const float deltaSeconds) {
        EditCamera &camera = session_->camera;
        ImGuiIO &io = ImGui::GetIO();
        // Studio controls: hold right mouse to look, WASD/QE to fly, wheel to
        // dolly (or change speed while looking), F to frame the selection.
        if (viewport_.hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            viewport_.looking = true;
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Right))
            viewport_.looking = false;

        if (viewport_.looking) {
            camera.yaw -= io.MouseDelta.x * 0.004f;
            camera.pitch -= io.MouseDelta.y * 0.004f;
            float speed = config_.cameraSpeed * (io.KeyShift ? 3.0f : 1.0f);
            glm::vec3 move{0.0f};
            if (ImGui::IsKeyDown(ImGuiKey_W)) move += camera.forward();
            if (ImGui::IsKeyDown(ImGuiKey_S)) move -= camera.forward();
            if (ImGui::IsKeyDown(ImGuiKey_D)) move += camera.right();
            if (ImGui::IsKeyDown(ImGuiKey_A)) move -= camera.right();
            if (ImGui::IsKeyDown(ImGuiKey_E)) move.y += 1.0f;
            if (ImGui::IsKeyDown(ImGuiKey_Q)) move.y -= 1.0f;
            if (glm::length(move) > 0.0f)
                camera.position += glm::normalize(move) * speed * deltaSeconds;
            if (io.MouseWheel != 0.0f)
                config_.cameraSpeed = std::clamp(config_.cameraSpeed * (io.MouseWheel > 0 ? 1.2f : 1.0f / 1.2f), 0.5f, 400.0f);
        } else if (viewport_.hovered && io.MouseWheel != 0.0f) {
            camera.position += camera.forward() * io.MouseWheel * std::max(1.0f, config_.cameraSpeed * 0.15f);
        }

        if (viewport_.focused && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F, false)) {
            if (auto *positional = dynamic_cast<engine::PositionalInstance *>(session_->primarySelection())) {
                float radius = 2.0f;
                if (auto *part = dynamic_cast<engine::BasePart *>(positional))
                    radius = std::max(1.0f, glm::length(part->size()));
                camera.position = positional->worldPosition() - camera.forward() * (radius * 2.0f + 2.0f);
            }
        }
        camera.apply();
    }

    // ---- picking ------------------------------------------------------------------

    Instance *EditorApp::pick(const ImVec2 mouse, const ImVec2 origin, const ImVec2 size) {
        const glm::vec2 ndc{(mouse.x - origin.x) / size.x * 2.0f - 1.0f, 1.0f - (mouse.y - origin.y) / size.y * 2.0f};
        const glm::mat4 inverse = glm::inverse(viewport_.projection * viewport_.view);
        glm::vec4 nearPoint = inverse * glm::vec4{ndc, 0.0f, 1.0f};
        glm::vec4 farPoint = inverse * glm::vec4{ndc, 1.0f, 1.0f};
        nearPoint /= nearPoint.w;
        farPoint /= farPoint.w;
        const glm::vec3 rayOrigin{nearPoint};
        const glm::vec3 rayDirection = glm::normalize(glm::vec3{farPoint} - glm::vec3{nearPoint});

        Instance *best = nullptr;
        float bestDistance = std::numeric_limits<float>::infinity();
        for (Instance *instance : engine_.world().descendants()) {
            if (engine_.isEngineOwned(*instance))
                continue;
            std::optional<float> hit;
            if (auto *part = dynamic_cast<engine::BasePart *>(instance)) {
                const auto *asPart = dynamic_cast<engine::Part *>(part);
                if (asPart && asPart->shape() == engine::Part::Shape::Ball)
                    hit = raySphere(rayOrigin, rayDirection, part->worldPosition(),
                                    0.5f * std::max({part->size().x, part->size().y, part->size().z}));
                else
                    hit = rayBox(rayOrigin, rayDirection, part->worldPFrame(), part->size() * 0.5f);
            } else if (auto *positional = dynamic_cast<engine::PositionalInstance *>(instance)) {
                // Attachments, lights, cameras: a small grab sphere.
                hit = raySphere(rayOrigin, rayDirection, positional->worldPosition(),
                                markerSize(positional->worldPosition(), session_->camera.position) * 1.5f);
            }
            if (hit && *hit < bestDistance) {
                bestDistance = *hit;
                best = instance;
            }
        }
        return best;
    }

    // ---- gizmo (E1, D13) ----------------------------------------------------------

    void EditorApp::drawGizmo(const ImVec2 origin, const ImVec2 size) {
        auto *primary = dynamic_cast<engine::PositionalInstance *>(session_->primarySelection());
        if (primary == nullptr || session_->tool == Tool::Select || engine_.isEngineOwned(*primary)) {
            viewport_.gizmoActive = false;
            return;
        }
        ImGuizmo::SetOrthographic(false);
        ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
        ImGuizmo::SetRect(origin.x, origin.y, size.x, size.y);

        ImGuizmo::OPERATION operation = ImGuizmo::TRANSLATE;
        if (session_->tool == Tool::Rotate) operation = ImGuizmo::ROTATE;
        if (session_->tool == Tool::Scale) operation = ImGuizmo::SCALE;
        auto *part = dynamic_cast<engine::BasePart *>(primary);
        if (operation == ImGuizmo::SCALE && part == nullptr) {
            viewport_.gizmoActive = false;
            return;
        }
        const ImGuizmo::MODE mode = session_->localSpace || operation == ImGuizmo::SCALE ? ImGuizmo::LOCAL : ImGuizmo::WORLD;

        glm::mat4 matrix = matrixOf(primary->worldPFrame());
        if (operation == ImGuizmo::SCALE)
            matrix = glm::scale(matrix, part->size());
        glm::mat4 delta{1.0f};
        float snap[3]{0.0f, 0.0f, 0.0f};
        bool snapping = false;
        if (operation == ImGuizmo::TRANSLATE || operation == ImGuizmo::SCALE) {
            snapping = config_.moveSnapEnabled;
            snap[0] = snap[1] = snap[2] = config_.moveSnap;
        } else {
            snapping = config_.rotateSnapEnabled;
            snap[0] = config_.rotateSnap;
        }
        ImGuizmo::Manipulate(glm::value_ptr(viewport_.view), glm::value_ptr(viewport_.projection), operation, mode,
                             glm::value_ptr(matrix), glm::value_ptr(delta), snapping ? snap : nullptr);

        const bool using_ = ImGuizmo::IsUsing();
        if (using_ && !viewport_.gizmoActive)
            session_->beginTransform();
        if (using_) {
            if (operation == ImGuizmo::SCALE) {
                glm::vec3 scale, translation, skew;
                glm::vec4 perspective;
                glm::quat rotation;
                if (glm::decompose(matrix, scale, rotation, translation, skew, perspective))
                    session_->applyLive(*part, "Size", glm::max(glm::abs(scale), glm::vec3{0.01f}));
            } else {
                // The delta applies to every selected Instance, so multi-
                // selections move and rotate together.
                for (Instance *instance : session_->selection()) {
                    auto *positional = dynamic_cast<engine::PositionalInstance *>(instance);
                    if (positional == nullptr || engine_.isEngineOwned(*positional))
                        continue;
                    const glm::mat4 world = delta * matrixOf(positional->worldPFrame());
                    glm::mat4 local = world;
                    if (auto *parent = dynamic_cast<engine::PositionalInstance *>(positional->parent()))
                        local = glm::inverse(matrixOf(parent->worldPFrame())) * world;
                    const glm::vec3 position{local[3]};
                    const glm::quat rotation = glm::normalize(glm::quat_cast(glm::mat3{local}));
                    session_->applyLive(*positional, "Position", position);
                    if (operation == ImGuizmo::ROTATE)
                        session_->applyLive(*positional, "Orientation", rotation);
                }
            }
        }
        if (!using_ && viewport_.gizmoActive) {
            const char *label = operation == ImGuizmo::TRANSLATE ? "Move" : operation == ImGuizmo::ROTATE ? "Rotate" : "Scale";
            session_->commitTransform(label);
        }
        viewport_.gizmoActive = using_;
    }

    // ---- overlay: grid, debug draw, selection, HUD (D14) ---------------------------

    void EditorApp::drawViewportOverlay(const ImVec2 origin, const ImVec2 size) {
        ImDrawList *list = ImGui::GetWindowDrawList();
        list->PushClipRect(origin, {origin.x + size.x, origin.y + size.y}, true);
        const Projector project{viewport_.projection * viewport_.view, origin, size};
        const glm::vec3 eye = session_->mode() == PlayMode::Play
            ? glm::vec3{glm::inverse(viewport_.view)[3]} : session_->camera.position;
        const DebugDrawOptions &draw = session_->debugDraw;

        // Grid on the ground plane, 1 m cells, a stronger line every 10 m.
        if (draw.grid) {
            const float extent = 60.0f;
            const glm::vec3 center{std::round(eye.x), 0.0f, std::round(eye.z)};
            for (int i = -60; i <= 60; ++i) {
                const float offset = static_cast<float>(i);
                const bool major = (static_cast<int>(center.x) + i) % 10 == 0;
                const bool majorZ = (static_cast<int>(center.z) + i) % 10 == 0;
                project.line(list, {center.x + offset, 0.0f, center.z - extent}, {center.x + offset, 0.0f, center.z + extent},
                             theme::u32(theme::withAlpha(theme::kCeramicDim, major ? 0.22f : 0.07f)));
                project.line(list, {center.x - extent, 0.0f, center.z + offset}, {center.x + extent, 0.0f, center.z + offset},
                             theme::u32(theme::withAlpha(theme::kCeramicDim, majorZ ? 0.22f : 0.07f)));
            }
        }

        engine::physics::Simulation &simulation = engine_.simulation();
        const ImU32 shapeColor = theme::u32(theme::withAlpha(theme::hex(0xB2C4D6), 0.55f));
        for (Instance *instance : engine_.world().descendants()) {
            auto *physical = dynamic_cast<engine::PhysicalInstance *>(instance);
            if (physical == nullptr)
                continue;
            const auto handle = simulation.bodyFor(*physical);
            const engine::physics::RigidBody *body = handle ? simulation.body(*handle) : nullptr;
            if (body == nullptr)
                continue;
            const glm::mat4 bodyMatrix = matrixOf(body->worldPose);
            if (draw.shapes) {
                for (const auto &collider : body->colliders) {
                    const glm::mat4 transform = bodyMatrix * matrixOf(collider.localPose);
                    std::visit([&](const auto &shape) {
                        using T = std::decay_t<decltype(shape)>;
                        if constexpr (std::is_same_v<T, engine::physics::Shapes::Box>) {
                            project.box(list, transform, glm::vec3{shape.length, shape.height, shape.width} * 0.5f, shapeColor);
                        } else if constexpr (std::is_same_v<T, engine::physics::Shapes::Sphere>) {
                            for (int axis = 0; axis < 3; ++axis)
                                project.circle(list, transform, shape.radius, axis, shapeColor);
                        } else if constexpr (std::is_same_v<T, engine::physics::Shapes::Capsule>) {
                            const float half = shape.height * 0.5f;
                            project.circle(list, transform, shape.radius, 1, shapeColor, {0.0f, half, 0.0f});
                            project.circle(list, transform, shape.radius, 1, shapeColor, {0.0f, -half, 0.0f});
                            for (const float x : {-shape.radius, shape.radius}) {
                                project.line(list, glm::vec3{transform * glm::vec4{x, -half, 0.0f, 1.0f}},
                                             glm::vec3{transform * glm::vec4{x, half, 0.0f, 1.0f}}, shapeColor);
                                project.line(list, glm::vec3{transform * glm::vec4{0.0f, -half, x, 1.0f}},
                                             glm::vec3{transform * glm::vec4{0.0f, half, x, 1.0f}}, shapeColor);
                            }
                        } else {
                            for (std::size_t i = 0; i + 1 < shape.points.size(); ++i)
                                project.line(list, glm::vec3{transform * glm::vec4{shape.points[i], 1.0f}},
                                             glm::vec3{transform * glm::vec4{shape.points[i + 1], 1.0f}}, shapeColor);
                        }
                    }, collider.geometry);
                }
            }
            if (draw.centerOfMass) {
                const glm::vec3 center{bodyMatrix * glm::vec4{body->massProperties.center, 1.0f}};
                const float s = markerSize(center, eye);
                const ImU32 color = theme::u32(theme::hex(0xD8B98A));
                project.line(list, center - glm::vec3{s, 0, 0}, center + glm::vec3{s, 0, 0}, color, 1.5f);
                project.line(list, center - glm::vec3{0, s, 0}, center + glm::vec3{0, s, 0}, color, 1.5f);
                project.line(list, center - glm::vec3{0, 0, s}, center + glm::vec3{0, 0, s}, color, 1.5f);
            }
            if (draw.velocity && glm::length(body->linearVelocity) > 0.01f) {
                const glm::vec3 start = body->worldPose.position;
                project.line(list, start, start + body->linearVelocity * 0.25f, theme::u32(theme::kInfo), 2.0f);
            }
        }

        // Joints: anchors with their frames, and the gap between paired
        // anchors drawn in red (the constraint's position error).
        if (draw.joints) {
            for (Instance *instance : engine_.world().descendants()) {
                if (auto *attachment = dynamic_cast<engine::Attachment *>(instance)) {
                    const engine::PFrame frame = attachment->worldPFrame();
                    const float s = markerSize(frame.position, eye);
                    project.line(list, frame.position, frame.position + frame.rotation * glm::vec3{s * 2, 0, 0},
                                 theme::u32(theme::hex(0xC4544F)), 1.5f);
                    project.line(list, frame.position, frame.position + frame.rotation * glm::vec3{0, s * 2, 0},
                                 theme::u32(theme::hex(0x5FA86A)), 1.5f);
                    project.line(list, frame.position, frame.position + frame.rotation * glm::vec3{0, 0, s * 2},
                                 theme::u32(theme::hex(0x5A86C4)), 1.5f);
                    ImVec2 screen;
                    if (project.point(frame.position, screen))
                        list->AddCircleFilled(screen, 3.0f, theme::u32(theme::kCeramic));
                } else if (auto *constraint = dynamic_cast<engine::Constraint *>(instance)) {
                    if (constraint->attachmentA() && constraint->attachmentB()) {
                        const glm::vec3 a = constraint->attachmentA()->worldPosition();
                        const glm::vec3 b = constraint->attachmentB()->worldPosition();
                        const bool apart = glm::length(a - b) > 0.01f;
                        project.line(list, a, b, theme::u32(apart ? theme::kError : theme::withAlpha(theme::kCeramic, 0.5f)),
                                     apart ? 2.0f : 1.0f);
                    }
                }
            }
        }

        if (draw.contacts)
            for (const auto &[point, normal] : viewport_.contacts) {
                ImVec2 screen;
                if (project.point(point, screen))
                    list->AddRectFilled({screen.x - 2.5f, screen.y - 2.5f}, {screen.x + 2.5f, screen.y + 2.5f},
                                        theme::u32(theme::kWarning));
                project.line(list, point, point + normal * markerSize(point, eye) * 3.0f, theme::u32(theme::kWarning));
            }

        // Selection: accent outline (D10: the accent marks selection).
        for (Instance *instance : session_->selection()) {
            if (auto *part = dynamic_cast<engine::BasePart *>(instance)) {
                project.box(list, matrixOf(part->worldPFrame()), part->size() * 0.5f + glm::vec3{0.01f},
                            theme::u32(theme::kAccent), 2.0f);
            } else if (auto *positional = dynamic_cast<engine::PositionalInstance *>(instance)) {
                ImVec2 screen;
                if (project.point(positional->worldPosition(), screen))
                    list->AddCircle(screen, 8.0f, theme::u32(theme::kAccent), 0, 2.0f);
            }
        }
        // UI layout is in surface points; map it into the displayed viewport.
        if (session_->mode() != PlayMode::Play) {
            auto *object = dynamic_cast<engine::GuiObject *>(session_->primarySelection());
            auto *uiService = engine_.getService<engine::UiService>();
            if (object && uiService && uiService->isDrawnForEditing(*object)) {
                const glm::vec2 surface = uiService->surfaceSize();
                if (surface.x > 0.0f && surface.y > 0.0f) {
                    const glm::vec2 position = object->absolutePosition();
                    const glm::vec2 extent = object->absoluteSize();
                    const ImVec2 min{origin.x + position.x * size.x / surface.x,
                                     origin.y + position.y * size.y / surface.y};
                    const ImVec2 max{min.x + extent.x * size.x / surface.x,
                                     min.y + extent.y * size.y / surface.y};
                    list->AddRect(min, max, theme::u32(theme::kAccent), 0.0f, 2.0f);
                }
            }
        }
        // Lights and cameras have no geometry; give them a marker to click.
        for (Instance *instance : engine_.world().descendants()) {
            const bool light = dynamic_cast<engine::LightInstance *>(instance) != nullptr;
            const bool camera = dynamic_cast<engine::CameraInstance *>(instance) != nullptr;
            if ((!light && !camera) || engine_.isEngineOwned(*instance))
                continue;
            ImVec2 screen;
            if (project.point(static_cast<engine::PositionalInstance *>(instance)->worldPosition(), screen))
                ui::drawIcon(list, light ? ui::Icon::Light : ui::Icon::Camera, {screen.x - 9.0f, screen.y - 9.0f}, 18.0f,
                             theme::u32(theme::kCeramicDim));
        }

        // Mode cue: the one loud element (D14).
        theme::Color modeColor{};
        const char *pill = nullptr;
        if (session_->scriptPause()) {
            modeColor = theme::kWarning;
            pill = "SCRIPT PAUSED";
        } else if (session_->paused()) {
            modeColor = theme::kWarning;
            pill = "PAUSED";
        } else if (session_->mode() == PlayMode::Play) {
            modeColor = theme::kSuccess;
            pill = "PLAYING";
        } else if (session_->mode() == PlayMode::Run) {
            modeColor = theme::kInfo;
            pill = "RUNNING";
        }
        if (pill != nullptr) {
            list->AddRect(origin, {origin.x + size.x, origin.y + size.y}, theme::u32(modeColor), 0.0f, 2.0f);
            const ImVec2 text = ImGui::CalcTextSize(pill);
            const ImVec2 min{origin.x + (size.x - text.x) * 0.5f - 10.0f, origin.y + 8.0f};
            list->AddRectFilled(min, {min.x + text.x + 20.0f, min.y + text.y + 6.0f}, theme::u32(modeColor), 2.0f);
            list->AddText({min.x + 10.0f, min.y + 3.0f}, theme::u32(theme::kGunmetal0), pill);
        }
        list->PopClipRect();

        // HUD chips, quiet and edge-docked.
        const auto chip = [&](const ImVec2 position, const std::string &text, const theme::Color color) {
            const ImVec2 textSize = ImGui::CalcTextSize(text.c_str());
            list->AddRectFilled(position, {position.x + textSize.x + 12.0f, position.y + textSize.y + 6.0f},
                                theme::u32(theme::withAlpha(theme::kGunmetal0, 0.78f)), 2.0f);
            list->AddRect(position, {position.x + textSize.x + 12.0f, position.y + textSize.y + 6.0f},
                          theme::u32(theme::kSeam), 2.0f);
            list->AddText({position.x + 6.0f, position.y + 3.0f}, theme::u32(color), text.c_str());
            return textSize.x + 16.0f;
        };
        const char *toolName = session_->tool == Tool::Select ? "Select" : session_->tool == Tool::Move ? "Move"
                               : session_->tool == Tool::Rotate ? "Rotate" : "Scale";
        std::string toolChip = toolName;
        char snapText[32];
        if (session_->tool == Tool::Move || session_->tool == Tool::Scale) {
            std::snprintf(snapText, sizeof(snapText), "%.2f m", config_.moveSnap);
            toolChip += config_.moveSnapEnabled ? std::string{" \xC2\xB7 "} + snapText : std::string{" \xC2\xB7 free"};
        } else if (session_->tool == Tool::Rotate) {
            std::snprintf(snapText, sizeof(snapText), "%.0f\xC2\xB0", config_.rotateSnap);
            toolChip += config_.rotateSnapEnabled ? std::string{" \xC2\xB7 "} + snapText : std::string{" \xC2\xB7 free"};
        }
        if (session_->localSpace) toolChip += " \xC2\xB7 local";
        chip({origin.x + 8.0f, origin.y + 8.0f}, toolChip, theme::kAccent);
        char bottom[64];
        std::snprintf(bottom, sizeof(bottom), "cam %.0f m/s", config_.cameraSpeed);
        float x = origin.x + 8.0f;
        x += chip({x, origin.y + size.y - 28.0f}, bottom, theme::kCeramicDim);
        std::snprintf(bottom, sizeof(bottom), "%.0f fps", viewport_.fps);
        chip({x, origin.y + size.y - 28.0f}, bottom, theme::kCeramicDim);

        // Debug-draw toggles, top right (clickable chips).
        struct Toggle { const char *label; bool *value; const char *title; const char *body; };
        Toggle toggles[]{
            {"Shapes", &session_->debugDraw.shapes, "Collision shapes", "Draw every collider as a wireframe."},
            {"Contacts", &session_->debugDraw.contacts, "Contact points", "Contact points and normals while simulating."},
            {"Joints", &session_->debugDraw.joints, "Joints and constraints", "Attachment frames; red lines are joint error."},
            {"COM", &session_->debugDraw.centerOfMass, "Center of mass", "Per-body center of mass."},
            {"Velocity", &session_->debugDraw.velocity, "Linear velocity", "Arrow length is a quarter second of travel."},
        };
        float right = origin.x + size.x - 8.0f;
        for (int i = static_cast<int>(std::size(toggles)) - 1; i >= 0; --i) {
            const Toggle &toggle = toggles[i];
            const ImVec2 textSize = ImGui::CalcTextSize(toggle.label);
            right -= textSize.x + 12.0f;
            ImGui::SetCursorScreenPos({right, origin.y + 8.0f});
            ImGui::PushID(toggle.label);
            ImGui::PushStyleColor(ImGuiCol_Button, theme::vec4(*toggle.value ? theme::kSteel3 : theme::withAlpha(theme::kGunmetal0, 0.78f)));
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(*toggle.value ? theme::kCeramic : theme::kCeramicFaint));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6.0f, 3.0f});
            if (ImGui::Button(toggle.label))
                *toggle.value = !*toggle.value;
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                ui::tooltip(toggle.title, toggle.body);
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
            ImGui::PopID();
            right -= 2.0f;
        }
    }

    // ---- the panel ------------------------------------------------------------------------

    void EditorApp::syncContactListeners(const bool wanted) {
        if (wanted == !contactConnections_.empty()) return;
        if (wanted) {
            // Contacts arrive during simulation steps; keep the latest set.
            const auto collect = [this](const engine::physics::ContactEvent &event) {
                if (viewport_.contacts.size() < 512)
                    viewport_.contacts.emplace_back(event.point, event.normal);
            };
            contactConnections_.push_back(engine_.simulation().ContactBegin.connect(collect));
            contactConnections_.push_back(engine_.simulation().ContactPersist.connect(collect));
        } else {
            for (auto &connection : contactConnections_) connection.disconnect();
            contactConnections_.clear();
            viewport_.contacts.clear();
        }
    }

    void EditorApp::drawViewport() {
        Panel &state = panel("viewport");
        if (!state.visible) {
            viewport_.hovered = viewport_.focused = false;
            syncContactListeners(false);
            return;
        }
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        const bool open = ImGui::Begin("Viewport", &state.visible, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        if (!open) {
            viewport_.hovered = viewport_.focused = false;
            syncContactListeners(false);
            ImGui::End();
            return;
        }
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 size = ImGui::GetContentRegionAvail();
        viewport_.origin = origin;
        viewport_.size = size;
        viewport_.focused = ImGui::IsWindowFocused();
        ui_.sceneViewport(size);
        viewport_.hovered = ImGui::IsItemHovered();
        if (size.x < 2.0f || size.y < 2.0f) {
            syncContactListeners(false);
            ImGui::End();
            return;
        }
        syncContactListeners(session_ != nullptr && session_->debugDraw.contacts);

        // Assets dropped onto the scene become MeshParts where they land.
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload *payload = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                const std::string assetId{static_cast<const char *>(payload->Data)};
                glm::vec3 position = session_->camera.position + session_->camera.forward() * 10.0f;
                const glm::vec3 direction = session_->camera.forward();
                if (direction.y < -0.05f) {
                    // Onto the ground plane under the camera's view.
                    const float t = -session_->camera.position.y / direction.y;
                    if (t > 0.0f && t < 500.0f)
                        position = session_->camera.position + direction * t;
                }
                session_->insertMeshAsset(assetId, position);
            }
            ImGui::EndDragDropTarget();
        }

        if (session_->mode() != PlayMode::Play)
            updateEditCamera(ImGui::GetIO().DeltaTime);

        // The camera the frame renders from (game camera while playing).
        const engine::CameraInstance *camera = session_->mode() == PlayMode::Play
            ? engine_.observer().currentCamera() : session_->camera.camera.get();
        if (camera == nullptr)
            camera = session_->camera.camera.get();
        const auto renderCamera = camera->renderCamera(size.x / size.y);
        viewport_.view = renderCamera.view;
        viewport_.projection = renderCamera.projection;

        drawViewportOverlay(origin, size);
        // The scene image has no item ID, so a hovered item here is a HUD chip.
        const bool hudHovered = ImGui::IsAnyItemHovered();
        auto *terrain = dynamic_cast<engine::TerrainInstance *>(session_->primarySelection());
        const bool brush = sculptEnabled_ && terrain && session_->mode() == PlayMode::Edit;
        if (brush && viewport_.hovered && !hudHovered && !viewport_.looking) {
            const ImVec2 mouse = ImGui::GetMousePos();
            const glm::vec2 ndc{(mouse.x - origin.x) / size.x * 2.0f - 1.0f,
                                1.0f - (mouse.y - origin.y) / size.y * 2.0f};
            const glm::mat4 inverse = glm::inverse(viewport_.projection * viewport_.view);
            glm::vec4 nearPoint = inverse * glm::vec4{ndc, 0.0f, 1.0f};
            glm::vec4 farPoint = inverse * glm::vec4{ndc, 1.0f, 1.0f};
            nearPoint /= nearPoint.w;
            farPoint /= farPoint.w;
            if (const auto hit = terrain->raycast(glm::vec3{nearPoint}, glm::vec3{farPoint - nearPoint})) {
                const float radius = std::min(sculptRadius_, terrain->size());
                const Projector projector{viewport_.projection * viewport_.view, origin, size};
                ImDrawList *list = ImGui::GetWindowDrawList();
                list->PushClipRect(origin, {origin.x + size.x, origin.y + size.y}, true);
                glm::vec3 previous{};
                for (int i = 0; i <= 48; ++i) {
                    const float angle = static_cast<float>(i) * 6.2831853f / 48.0f;
                    const float x = hit->x + std::cos(angle) * radius;
                    const float z = hit->z + std::sin(angle) * radius;
                    const glm::vec3 point{x, terrain->heightAt(x, z) + 0.2f, z};
                    if (i) projector.line(list, previous, point, theme::u32(theme::kAccent), 2.0f);
                    previous = point;
                }
                list->PopClipRect();
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    session_->beginTransform();
                    viewport_.sculpting = true;
                    viewport_.sculptLastPoint.reset();
                }
                if (viewport_.sculpting && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    const float sign = (sculptLower_ != ImGui::GetIO().KeyShift) ? -1.0f : 1.0f;
                    const glm::vec2 current{hit->x, hit->z};
                    const glm::vec2 previous = viewport_.sculptLastPoint.value_or(current);
                    const float distance = glm::length(current - previous);
                    const int steps = std::clamp(static_cast<int>(std::ceil(distance / std::max(radius * 0.5f, 0.1f))), 1, 128);
                    const float amount = sign * sculptStrength_ * std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f) / steps;
                    for (int i = 1; i <= steps; ++i)
                        terrain->sculpt(glm::mix(previous, current, static_cast<float>(i) / steps), radius, amount);
                    viewport_.sculptLastPoint = current;
                }
            } else {
                viewport_.sculptLastPoint.reset();
            }
        } else {
            viewport_.sculptLastPoint.reset();
        }
        if (viewport_.sculpting && (!brush || !ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
            session_->commitTransform("Sculpt terrain");
            viewport_.sculpting = false;
            viewport_.sculptLastPoint.reset();
        }
        if (session_->mode() == PlayMode::Edit || session_->mode() == PlayMode::Run)
            drawGizmo(origin, size);
        else
            viewport_.gizmoActive = false;

        // Click to select (Studio): not while flying, over the gizmo or HUD.
        if (viewport_.hovered && !hudHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            !brush && !viewport_.looking && !ImGuizmo::IsOver() && !ImGuizmo::IsUsing() && session_->mode() != PlayMode::Play) {
            Instance *hit = nullptr;
            if (auto *uiService = engine_.getService<engine::UiService>()) {
                const glm::vec2 surface = uiService->surfaceSize();
                const ImVec2 mouse = ImGui::GetMousePos();
                if (surface.x > 0.0f && surface.y > 0.0f)
                    hit = uiService->pickForEditing({(mouse.x - origin.x) * surface.x / size.x,
                                                     (mouse.y - origin.y) * surface.y / size.y});
            }
            if (!hit) hit = pick(ImGui::GetMousePos(), origin, size);
            const bool additive = ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper || ImGui::GetIO().KeyShift;
            if (hit != nullptr) session_->select(hit, additive);
            else if (!additive) session_->clearSelection();
        }
        // Contacts are per frame.
        if (!session_->paused())
            viewport_.contacts.clear();
        ImGui::End();
    }
}
