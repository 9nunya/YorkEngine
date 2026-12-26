#include "editor/documentation.hxx"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include "ui/theme.hxx"
#include "ui/widgets.hxx"

namespace york::editor::detail {
    std::vector<DocTopic> builtinDocumentationTopics();
}

namespace york::editor {
    namespace theme = ui::theme;

    namespace {
        // ---- text helpers ----------------------------------------------------

        [[nodiscard]] std::string trim(const std::string_view text) {
            std::size_t begin = 0;
            while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])))
                ++begin;
            std::size_t end = text.size();
            while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
                --end;
            return std::string{text.substr(begin, end - begin)};
        }

        [[nodiscard]] std::string_view trimView(const std::string_view text) {
            std::size_t begin = 0;
            while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])))
                ++begin;
            std::size_t end = text.size();
            while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
                --end;
            return text.substr(begin, end - begin);
        }

        [[nodiscard]] bool startsWith(const std::string_view text, const std::string_view prefix) {
            return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
        }

        [[nodiscard]] std::string lower(const std::string_view text) {
            std::string result{text};
            std::transform(result.begin(), result.end(), result.begin(),
                           [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return result;
        }

        [[nodiscard]] bool containsInsensitive(const std::string_view text, const std::string_view query) {
            if (query.empty())
                return true;
            return lower(text).find(lower(query)) != std::string::npos;
        }

        [[nodiscard]] std::vector<std::string> splitLines(const std::string_view text) {
            std::vector<std::string> lines;
            std::size_t start = 0;
            while (start <= text.size()) {
                const std::size_t end = text.find('\n', start);
                if (end == std::string_view::npos) {
                    lines.emplace_back(text.substr(start));
                    break;
                }
                lines.emplace_back(text.substr(start, end - start));
                start = end + 1;
            }
            if (!lines.empty() && lines.back().empty())
                lines.pop_back();
            return lines;
        }

        [[nodiscard]] int braceDelta(const std::string_view text) {
            int delta = 0;
            for (const char c : text) {
                if (c == '{') ++delta;
                else if (c == '}') --delta;
            }
            return delta;
        }

        // Comments directly above a declaration become its summary.
        void appendComment(std::string &pending, const std::string_view line) {
            const std::string_view trimmed = trimView(line);
            if (!startsWith(trimmed, "--"))
                return;
            std::string_view content = trimmed.substr(2);
            if (!content.empty() && content.front() == '!')
                return; // --!strict, --!context, ...
            if (!content.empty() && content.front() == ' ')
                content.remove_prefix(1);
            if (!pending.empty())
                pending += ' ';
            pending += content;
        }

        // ---- curated descriptions -------------------------------------------

        [[nodiscard]] const std::map<std::string, std::string> &classNotes() {
            static const std::map<std::string, std::string> notes{
                {"YorkInstance", "Base class of every Instance: a name, a parent, children, and lifetime methods."},
                {"World", "The single authoritative Instance tree. Owned by the engine; scripts add and remove children but never destroy the World itself."},
                {"Camera", "A positional camera. The observer's current camera renders Play; FieldOfView and the near/far planes control the projection."},
                {"Observer", "Engine-owned camera selector. Assign CurrentCamera to render Play, Run, and cutscenes from a scene Camera."},
                {"Light", "A positional light source. The engine gathers every Light in the World for the frame."},
                {"Attachment", "A named point on a positional Instance. Constraints join two Attachments."},
                {"Constraint", "Base class for joints. Joins AttachmentA and AttachmentB, can break past a force or torque threshold."},
                {"WeldConstraint", "Rigidly joins two Attachments, so the bodies move as one."},
                {"BallSocketConstraint", "A ball joint with optional swing and twist limits."},
                {"HingeConstraint", "A one-axis rotational joint with optional limits and a motor."},
                {"PrismaticConstraint", "A one-axis translational joint with optional limits and a motor."},
                {"SpringConstraint", "A spring along the attachment axis with rest length, stiffness, and damping."},
                {"MotorConstraint", "Drives one attachment frame toward a target frame with force and torque limits."},
                {"Part", "A solid primitive body with a shape, size, colour, material, and physics properties."},
                {"MeshPart", "A model mesh. A skinned MeshPart deforms with its skeleton and can be posed by an Animator."},
                {"Model", "A non-positional group. Children keep their own frames; the pivot moves them together."},
                {"Sound", "A 2D or 3D sound source. Parent it to a positional Instance for attenuation."},
                {"Animator", "Plays animation clips onto the Instance it is parented to, matching targets by name."},
                {"Terrain", "A square procedural heightfield centred on the World origin."},
                {"Forest", "Scatters instanced trees over its parent Terrain, choosing LODs by distance."},
                {"Grass", "Draws procedural grass blades around the camera over its parent Terrain."},
                {"ParticleEmitter", "Gives off particles in layers: dust, sparks, smoke, mist, chips, blade trails, auras."},
                {"Fluid", "A body of liquid simulated on the GPU against parts and Terrain, drawn as one surface."},
                {"WaterBody", "A box of water (pond, river, sea) with waves from the wind; floating bodies get buoyancy and drag."},
                {"FluidMaterial", "What a Fluid is made of: density, viscosity, elasticity, colour; presets Water to Mud."},
                {"ScreenGui", "A 2D UI root. ScreenGuis live anywhere under game.World and draw over the scene."},
                {"GuiObject", "Base class for 2D UI objects: position, size, anchor, visibility, and pointer events."},
                {"TextGuiObject", "Shared text properties for labels, buttons, and text boxes."},
                {"TextLabel", "A non-interactive text element."},
                {"TextButton", "A clickable text element; Activated fires for clicks and keyboard activation."},
                {"TextBox", "An editable text field with focus events."},
                {"ImageGuiObject", "Shared image properties for image labels and buttons."},
                {"ImageLabel", "A non-interactive image element."},
                {"ImageButton", "A clickable image element."},
                {"ScrollingFrame", "A frame with a scrollable canvas."},
                {"UICorner", "Rounds the parent's corners. CornerRadius scale is a fraction of its shorter side."},
                {"UIStroke", "Draws a border inside the parent's outline."},
                {"UIPadding", "Insets the parent's content."},
                {"UIListLayout", "Stacks the parent's children along one axis."},
                {"UIGridLayout", "Arranges the parent's children in a grid."},
                {"UISizeConstraint", "Clamps the parent's size in pixels."},
                {"UIAspectRatioConstraint", "Preserves an aspect ratio for the parent."},
                {"InputService", "Actions, keys, gamepad axes, mouse deltas, and mouse capture for the game."},
                {"RunService", "Frame and physics-step signals plus the game time scale."},
                {"SceneService", "Requests a replace-load of a saved scene by name."},
                {"AudioService", "Mixes Sound instances and one-shot effects; master and group volume, listener, voice limit."},
                {"UiService", "The UI surface size and pointer-over-UI state."},
                {"NetworkService", "Typed multiplayer: events, functions, players, kicking, replication, network ownership. Also game.Net."},
                {"ShellService", "The engine-owned interface (F9 debug panel, kick and error notices); games may disable the optional ones."},
                {"WindowService", "Window position, size, fullscreen, borderless, and title control."},
                {"FileSystem", "Sandboxed file access below the project's configured root."},
            };
            return notes;
        }

        [[nodiscard]] const std::map<std::string, std::string> &memberNotes() {
            static const std::map<std::string, std::string> notes{
                {"World.Gravity", "Acceleration applied to dynamic bodies, in m/s². Defaults to (0, -9.81, 0)."},
                {"World.Raycast", "Returns the first hit along a ray, or nil. The ignored Instance and its descendants are skipped."},
                {"World.GetContacts", "Body pairs the solver held apart during the last fixed tick, with the normal impulse summed over substeps. Pass a part or a CollisionGroup second to get only its own."},
                {"PositionalInstance.Position", "Position local to the nearest positional parent, in metres."},
                {"PositionalInstance.PFrame", "Position and rotation local to the nearest positional parent."},
                {"PositionalInstance.WorldPFrame", "The computed frame in the World."},
                {"PositionalInstance.GetPivot", "The World frame used as this Instance's pivot."},
                {"PositionalInstance.PivotTo", "Moves the Instance so its pivot lands on the given frame."},
                {"Model.PrimaryPart", "When set, the model's pivot is this part's frame."},
                {"Model.WorldPivot", "The group's pivot frame; starts at the centre of the first parts added."},
                {"Model.PivotTo", "Moves every positional descendant so the model pivot lands on the frame."},
                {"Model.MoveTo", "Moves the model pivot to a world position."},
                {"Model.TranslateBy", "Offsets the model pivot by a world-space vector."},
                {"Model.GetBoundingBox", "The oriented box around every part: centre frame and size."},
                {"Model.GetExtentsSize", "The size of the model's bounding box."},
                {"Camera.FieldOfView", "Vertical field of view in degrees."},
                {"Observer.CurrentCamera", "The Camera the observer renders from; nil keeps the last frame. Assign a Camera to switch shots."},
                {"Part.Size", "Size in metres. A capsule runs along local Y and its caps extend beyond the segment."},
                {"Part.Shape", "Box, Cylinder, Ball, or Capsule."},
                {"Part.Color", "Tints the material; white leaves it unchanged."},
                {"Part.RoughnessOverride", "-1 uses the material; otherwise 0..1."},
                {"Part.Velocity", "Linear velocity in m/s."},
                {"Part.AngularVelocity", "Angular velocity in rad/s."},
                {"Part.Friction", "Surface friction. A contact uses the geometric mean of both surfaces."},
                {"Part.CollisionGroup", "Parts sharing the same non-zero group never collide with one another; 0 collides normally."},
                {"Part.CollisionCategory", "Category bits; collides only with parts whose mask includes them."},
                {"Part.CollisionMask", "Bits of the categories this part collides with."},
                {"Part.SelfCollide", "Within a shared CollisionGroup, lets category/mask decide instead of the group blocking. Two different self-colliding groups always collide."},
                {"Part.MoveKinematic", "Moves a Kinematic part to a PFrame by the next step, with the implied velocity."},
                {"Part.CanCollide", "Whether this body takes part in collision."},
                {"Part.FluidCollide", "Whether liquid collides with this body. Turn it off on a rig's bone shapes when its skinned MeshParts are the surface the liquid should meet (each bone's skin hull collides instead)."},
                {"Part.BodyMode", "Static, Dynamic, or Kinematic."},
                {"Part.ApplyImpulse", "Changes velocity immediately; the optional world point adds torque."},
                {"Part.ApplyForce", "Applies a force for one fixed tick; the optional world point adds torque."},
                {"Part.SetMass", "Sets mass in kilograms; the inertia tensor follows the shape."},
                {"Part.SetDamping", "Removes linear and angular velocity over time."},
                {"Part.SetContinuousCollision", "Enables continuous collision for fast, small bodies."},
                {"MeshPart.MeshAsset", "The mesh asset ID, optionally with #mesh-index for a multi-mesh file."},
                {"MeshPart.IsSkinned", "Whether the mesh has a skeleton and deforms with it."},
                {"MeshPart.GetJointNames", "Every joint name in the mesh's skeleton."},
                {"MeshPart.GetJointPFrame", "The joint frame local to its parent joint, in the current pose."},
                {"MeshPart.GetJointWorldPFrame", "The joint frame in the World; attach a weapon or effect to a hand."},
                {"MeshPart.SetJointPFrame", "Poses one joint directly; an Animator driving the same joint overwrites it next update."},
                {"MeshPart.SetHandCurl", "Curls a hand whose bind-space joint Y runs from wrist to fingers."},
                {"MeshPart.Stain", "Lays a soft stain (colour, coverage, wetness) into the part's UV-space stain texture; follows the pose."},
                {"MeshPart.ClearStains", "Wipes every stain on the part on the next frame."},
                {"MeshPart.SetWounds", "Lays images from a sheet on the skin (bruises, cuts, bullet holes), with relief; replaces the ones before."},
                {"MeshPart.GetSkinVertexPrimitive", "Which primitive (material) of the mesh a skin vertex is on, from 1."},
                {"MeshPart.GetRestDirection", "A World direction as the resting mesh has it at a skin vertex, for a wound's Down."},
                {"MeshPart.StainResolution", "Edge of the part's stain texture in texels; 0 turns stains off."},
                {"MeshPart.StainAbsorbency", "0..1: how far wetness spreads through the surface and how dark it turns soaked."},
                {"MeshPart.GetClosestSkinVertex", "A stable vertex index near a world point, or nil."},
                {"MeshPart.GetSkinVertexWorldPFrame", "The deformed world frame of a skin vertex."},
                {"Animator.ClipRotation", "Maps clip model space to the rig's space for motors."},
                {"Animator.LoadAnimation", "Loads an imported or authored clip by asset ID, optionally #clip name or #index."},
                {"Animator.GetPlayingAnimationTracks", "Every track currently playing on this Animator."},
                {"Animator.GetJointPFrame", "What the last animation update wrote for a joint or Instance, or nil."},
                {"AnimationTrack.Play", "Fades in and starts the track; fade seconds, weight, speed."},
                {"AnimationTrack.Stop", "Fades the track out."},
                {"AnimationTrack.Priority", "Higher priorities take their weight first, so actions override movement."},
                {"AnimationTrack.TimePosition", "Playback position in seconds; writable."},
                {"InputService.RegisterAction", "Registers a named action from a key, key array, or Direction table."},
                {"InputService.GetActionDirection", "The current direction of a directional action: X right-minus-left, Y forward-minus-back, Z zero."},
                {"InputService.OnActionPress", "A filtered ActionChanged signal that only delivers Pressed for one action."},
                {"InputService.SetMouseBehavior", "Default, LockCenter, or LockCurrentPosition."},
                {"InputService.SetMouseCaptured", "True switches to LockCenter, false to Default."},
                {"RunService.PreSimulation", "Fires once per fixed physics tick, before the solver."},
                {"RunService.PostSimulation", "Fires once per fixed physics tick, after the solver and writeback."},
                {"RunService.Heartbeat", "Fires once per rendered frame, after physics, with real time."},
                {"RunService.SetTimeScale", "Simulated seconds per real second; each fixed tick is unchanged."},
                {"SceneService.LoadScene", "Replace-loads scenes/<name>.yorkscene at the end of the frame."},
                {"AudioService.PlayOneShot", "Starts a fire-and-forget sound; false when it did not start."},
                {"AudioService.SetGroupVolume", "Sets a named bus volume, 0..10. Groups exist once named."},
                {"AudioService.SetListener", "Listens from an Instance; nil returns to the camera."},
                {"AudioService.SetMaxVoices", "Caps simultaneous voices, 1..128. Quieter voices are cut first."},
                {"AudioService.IsDeviceAvailable", "False on a headless host; playback is tracked but not heard."},
                {"Sound.SoundAsset", "Audio asset ID. Changing it stops playback."},
                {"Sound.RollOffMinDistance", "Full volume inside this distance; 3D only under a positional Instance."},
                {"Sound.RollOffMaxDistance", "Silent past this distance."},
                {"Sound.AffectedByTimeScale", "Whether pitch follows RunService:SetTimeScale. Turn off for music."},
                {"Sound.TimePosition", "Playback position in seconds; writable."},
                {"Terrain.Size", "Metres across; Terrain is centred on the World origin."},
                {"Terrain.Resolution", "Height samples per side, 65..2049."},
                {"Terrain.GetHeight", "Ground height at world (x, z)."},
                {"Terrain.GetNormal", "Surface normal at world (x, z)."},
                {"Forest.TreeAsset", "Model asset whose nodes are named <variant>_LOD<n>."},
                {"Forest.GetTreesNear", "Trunk positions and radii within a horizontal radius, for collision."},
                {"Forest.PlaceTree", "Adds a hand-placed tree; its height follows the Terrain."},
                {"Grass.Density", "Clumps per square metre near the camera, 0..80."},
                {"Grass.Interact", "Bends blades transiently; callers replace interactions each frame."},
                {"Grass.Stain", "Leaves persistent blood on nearby clumps."},
                {"Fluid.Emit", "Adds volume m^3 of liquid at origin, each particle within spread radians of velocity."},
                {"Fluid.EmitStream", "Pours a coherent jet of radius and flow rate for duration seconds."},
                {"Fluid.EmitBox", "Fills a box at a PFrame with liquid at rest density."},
                {"Fluid.EmitSpray", "Throws volume m^3 of millimetre droplets within spread radians of velocity."},
                {"Fluid.Threads", "Little liquid flies as threads that stay joined, stretch and part."},
                {"Fluid.SprayBreakup", "Fast drops flying off on their own break up into spray droplets."},
                {"Fluid.GetSprayCount", "Spray droplets in flight, one to two frames late."},
                {"Fluid.Impacted", "Fires with position, normal, speed, volume and the Instance hit."},
                {"FluidMaterial.Preset", "Sets every property to a named liquid's; edits make it Custom."},
                {"GuiObject.Position", "Position relative to the parent, in scale plus pixels."},
                {"GuiObject.Size", "Size relative to the parent, in scale plus pixels."},
                {"GuiObject.AnchorPoint", "The 0..1 point of this object that Position refers to."},
                {"GuiObject.AbsolutePosition", "The resolved screen position from the last layout pass."},
                {"GuiObject.AbsoluteSize", "The resolved screen size from the last layout pass."},
                {"GuiObject.Activated", "A left click, or Enter/Space while the object is focused."},
                {"GuiObject.Interactable", "False disables input and gives the disabled look."},
                {"TextGuiObject.Font", "A registered font name or a font asset ID."},
                {"TextGuiObject.TextBounds", "The measured size of the current text."},
                {"TextBox.PlaceholderText", "Hint text shown while the box is empty and unfocused."},
                {"TextBox.FocusLost", "True when Enter submitted, false when focus moved away or Escape."},
                {"ScrollingFrame.CanvasSize", "The scrollable content size."},
                {"UIListLayout.Padding", "Space between children."},
                {"UIGridLayout.CellSize", "Size of one grid cell."},
                {"UICorner.CornerRadius", "Corner radius; scale is a fraction of the shorter side."},
                {"UIStroke.Thickness", "Border thickness in pixels."},
                {"UIPadding.PaddingLeft", "Inset on the left side of the parent's content."},
            };
            return notes;
        }

        [[nodiscard]] std::string classFallback(const std::string &name) {
            const auto found = classNotes().find(name);
            if (found != classNotes().end())
                return found->second;
            return "A " + name + " Instance.";
        }

        [[nodiscard]] std::string memberFallback(const std::string &className, const DocMember &member) {
            const auto found = memberNotes().find(className + "." + member.name);
            if (found != memberNotes().end())
                return found->second;
            if (member.function)
                return "Call on a " + className + ".";
            if (member.type.find("Signal") != std::string::npos)
                return "Event on a " + className + ".";
            return {};
        }

        // ---- definitions parser ---------------------------------------------

        [[nodiscard]] DocMember parseMember(const std::string_view line, const std::string &className,
                                            const std::string &summary) {
            DocMember member;
            member.summary = summary;
            std::string text = trim(line);
            if (startsWith(text, "read ")) {
                member.readOnly = true;
                text = trim(std::string_view{text}.substr(5));
            }
            if (startsWith(text, "function ")) {
                member.function = true;
                const std::string signature = trim(std::string_view{text}.substr(9));
                const std::size_t open = signature.find('(');
                if (open == std::string::npos) {
                    member.name = signature;
                    member.signature = signature;
                } else {
                    member.name = trim(std::string_view{signature}.substr(0, open));
                    int depth = 0;
                    std::size_t close = std::string::npos;
                    for (std::size_t index = open; index < signature.size(); ++index) {
                        if (signature[index] == '(') ++depth;
                        else if (signature[index] == ')') {
                            --depth;
                            if (depth == 0) {
                                close = index;
                                break;
                            }
                        }
                    }
                    std::string arguments = close == std::string::npos
                        ? signature.substr(open + 1)
                        : signature.substr(open + 1, close - open - 1);
                    std::string result;
                    if (close != std::string::npos) {
                        const std::size_t colon = signature.find(':', close);
                        if (colon != std::string::npos)
                            result = trim(std::string_view{signature}.substr(colon + 1));
                    }
                    arguments = trim(arguments);
                    if (arguments == "self")
                        arguments.clear();
                    else if (startsWith(arguments, "self,"))
                        arguments = trim(std::string_view{arguments}.substr(5));
                    member.type = result;
                    member.signature = member.name + "(" + arguments + ")" +
                                       (result.empty() ? std::string{} : ": " + result);
                }
            } else {
                const std::size_t colon = text.find(':');
                if (colon != std::string::npos) {
                    member.name = trim(std::string_view{text}.substr(0, colon));
                    member.type = trim(std::string_view{text}.substr(colon + 1));
                } else {
                    member.name = text;
                }
            }
            if (member.summary.empty())
                member.summary = memberFallback(className, member);
            return member;
        }

        void parseClasses(const std::vector<std::string> &lines, std::vector<DocClass> &classes) {
            DocClass current;
            std::string pending;
            bool inClass = false;
            for (const std::string &line : lines) {
                const std::string text = trim(line);
                if (text.empty()) {
                    pending.clear();
                    continue;
                }
                if (startsWith(text, "--")) {
                    appendComment(pending, text);
                    continue;
                }
                if (inClass) {
                    if (text == "end") {
                        if (current.summary.empty())
                            current.summary = classFallback(current.name);
                        classes.push_back(std::move(current));
                        current = {};
                        inClass = false;
                        pending.clear();
                        continue;
                    }
                    if (DocMember member = parseMember(text, current.name, pending); !member.name.empty())
                        current.members.push_back(std::move(member));
                    pending.clear();
                    continue;
                }
                if (startsWith(text, "declare extern type ")) {
                    std::string_view rest = std::string_view{text}.substr(20);
                    const std::size_t nameEnd = rest.find_first_of(" \t");
                    current.name = std::string{rest.substr(0, nameEnd)};
                    if (const std::size_t extends = rest.find(" extends "); extends != std::string_view::npos) {
                        std::string_view after = rest.substr(extends + 9);
                        const std::size_t baseEnd = after.find_first_of(" \t");
                        current.base = std::string{after.substr(0, baseEnd)};
                    }
                    current.summary = pending;
                    inClass = true;
                    pending.clear();
                    continue;
                }
                pending.clear();
            }
            if (inClass) {
                if (current.summary.empty())
                    current.summary = classFallback(current.name);
                classes.push_back(std::move(current));
            }
        }

        void parseEnumBlock(const std::string &block, std::vector<DocEnum> &enums) {
            const auto lines = splitLines(block);
            int depth = 0;
            bool inGroup = false;
            DocEnum current;
            for (std::size_t index = 0; index < lines.size(); ++index) {
                const std::string text = trim(lines[index]);
                if (index == 0) {
                    depth = braceDelta(text);
                    continue;
                }
                if (depth == 1 && startsWith(text, "read ") && text.find('{') != std::string::npos) {
                    if (inGroup && !current.name.empty())
                        enums.push_back(std::move(current));
                    current = {};
                    const std::size_t colon = text.find(':');
                    if (colon != std::string::npos)
                        current.name = trim(std::string_view{text}.substr(5, colon - 5));
                    inGroup = !current.name.empty();
                } else if (depth == 2 && inGroup) {
                    std::size_t position = 0;
                    while ((position = text.find("read ", position)) != std::string::npos) {
                        const std::size_t start = position + 5;
                        const std::size_t colon = text.find(':', start);
                        if (colon == std::string::npos)
                            break;
                        const std::string name = trim(std::string_view{text}.substr(start, colon - start));
                        const std::size_t item = text.find("EnumItem", colon);
                        if (item != std::string::npos && !name.empty() && name.find(' ') == std::string::npos)
                            current.values.push_back(name);
                        position = colon + 1;
                    }
                }
                depth += braceDelta(text);
                if (depth <= 1 && inGroup) {
                    if (!current.name.empty())
                        enums.push_back(std::move(current));
                    current = {};
                    inGroup = false;
                }
            }
            if (inGroup && !current.name.empty())
                enums.push_back(std::move(current));
        }

        void parseGlobalMembers(DocGlobal &global) {
            const auto lines = splitLines(global.declaration);
            int depth = 0;
            std::string pending;
            for (std::size_t index = 0; index < lines.size(); ++index) {
                const std::string text = trim(lines[index]);
                if (text.empty())
                    continue;
                if (startsWith(text, "--")) {
                    appendComment(pending, text);
                    continue;
                }
                if (index == 0) {
                    depth = braceDelta(text);
                    continue;
                }
                if (depth == 1 && startsWith(text, "read ")) {
                    std::string memberText = text;
                    if (!memberText.empty() && memberText.back() == ',')
                        memberText.pop_back();
                    DocMember member = parseMember(memberText, global.name, pending);
                    if (!member.name.empty() && member.name != "new")
                        global.members.push_back(std::move(member));
                    else if (member.name == "new")
                        global.members.insert(global.members.begin(), std::move(member));
                }
                pending.clear();
                depth += braceDelta(text);
            }
        }

        [[nodiscard]] const std::map<std::string, std::string> &globalNotes() {
            static const std::map<std::string, std::string> notes{
                {"Vector3", "A native 3D vector. Construct with Vector3.new(x, y, z); values are metres unless a property says otherwise."},
                {"Vector2", "A native 2D vector with Z = 0, used by UI and pointer APIs."},
                {"Quaternion", "A rotation. Components are (w, x, y, z) and construction normalizes. fromEuler takes yaw, pitch, roll in radians."},
                {"PFrame", "A position plus rotation. PFrame.new(position, rotation) accepts either part."},
                {"Color3", "An RGB colour with components 0..1. Color3.new(r, g, b)."},
                {"UDim", "A UI dimension: scale plus offset pixels."},
                {"UDim2", "A 2D UI dimension: X and Y UDims. fromScale and fromOffset are conveniences."},
                {"Instance", "Instance.new(className) creates a creatable class."},
                {"task", "Luau task scheduling: spawn, defer, delay, wait, cancel, synchronize, desynchronize."},
                {"Enum", "Enumerations: KeyCode, InputActionState, MouseBehavior, AnimationPriority, GamepadAxis."},
                {"game", "The service table. World, Camera, InputService, WindowService, FileSystem, AudioService/Audio, UiService, SceneService, and GetService."},
            };
            return notes;
        }

        void parseGlobals(const std::vector<std::string> &lines, std::vector<DocGlobal> &globals,
                          std::vector<DocEnum> &enums) {
            std::string pending;
            for (std::size_t index = 0; index < lines.size(); ++index) {
                const std::string text = trim(lines[index]);
                if (text.empty()) {
                    pending.clear();
                    continue;
                }
                if (startsWith(text, "--")) {
                    appendComment(pending, text);
                    continue;
                }
                if (startsWith(text, "declare extern type ")) {
                    pending.clear();
                    continue;
                }
                if (!startsWith(text, "declare ")) {
                    pending.clear();
                    continue;
                }
                const std::size_t colon = text.find(':');
                if (colon == std::string::npos) {
                    pending.clear();
                    continue;
                }
                DocGlobal global;
                global.name = trim(std::string_view{text}.substr(8, colon - 8));
                if (global.name.empty()) {
                    pending.clear();
                    continue;
                }
                global.summary = pending;
                const auto found = globalNotes().find(global.name);
                if (global.summary.empty() && found != globalNotes().end())
                    global.summary = found->second;
                std::string declaration;
                int depth = 0;
                std::size_t cursor = index;
                for (; cursor < lines.size(); ++cursor) {
                    declaration += trim(lines[cursor]);
                    declaration += '\n';
                    depth += braceDelta(lines[cursor]);
                    if (depth <= 0)
                        break;
                }
                index = cursor;
                global.declaration = trim(declaration);
                if (global.name == "Enum")
                    parseEnumBlock(global.declaration, enums);
                else
                    parseGlobalMembers(global);
                globals.push_back(std::move(global));
                pending.clear();
            }
        }

        void parseTypes(const std::vector<std::string> &lines, std::vector<DocTypeAlias> &types) {
            std::string pending;
            for (std::size_t index = 0; index < lines.size(); ++index) {
                const std::string text = trim(lines[index]);
                if (text.empty()) {
                    pending.clear();
                    continue;
                }
                if (startsWith(text, "--")) {
                    appendComment(pending, text);
                    continue;
                }
                if (!startsWith(text, "export type ")) {
                    pending.clear();
                    continue;
                }
                const std::size_t equals = text.find('=');
                if (equals == std::string::npos) {
                    pending.clear();
                    continue;
                }
                DocTypeAlias alias;
                alias.name = trim(std::string_view{text}.substr(12, equals - 12));
                alias.summary = pending;
                std::string definition = trim(std::string_view{text}.substr(equals + 1));
                int depth = braceDelta(definition);
                while (depth > 0 && index + 1 < lines.size()) {
                    ++index;
                    const std::string line = trim(lines[index]);
                    definition += "\n" + line;
                    depth += braceDelta(line);
                }
                alias.definition = definition;
                types.push_back(std::move(alias));
                pending.clear();
            }
        }

        void parseCreatable(const std::vector<std::string> &lines, std::vector<std::string> &creatable) {
            bool inside = false;
            int depth = 0;
            for (const std::string &line : lines) {
                const std::string text = trim(line);
                if (!inside && startsWith(text, "type InstanceClasses")) {
                    inside = true;
                    depth = braceDelta(text);
                    continue;
                }
                if (!inside)
                    continue;
                if (depth == 1) {
                    const std::size_t colon = text.find(':');
                    if (colon != std::string::npos) {
                        const std::string name = trim(std::string_view{text}.substr(0, colon));
                        if (!name.empty() && name.find(' ') == std::string::npos)
                            creatable.push_back(name);
                    }
                }
                depth += braceDelta(text);
                if (depth <= 0)
                    break;
            }
        }

        // ---- rendering helpers ----------------------------------------------

        enum class InlineStyle { Normal, Bold, Code };

        struct InlineToken {
            std::string text;
            InlineStyle style{InlineStyle::Normal};
        };

        void appendTokens(const std::string_view text, const InlineStyle style, std::vector<InlineToken> &tokens) {
            std::size_t start = 0;
            while (start < text.size()) {
                const std::size_t space = text.find(' ', start);
                const std::size_t end = space == std::string_view::npos ? text.size() : space + 1;
                tokens.push_back({std::string{text.substr(start, end - start)}, style});
                start = end;
            }
        }

        [[nodiscard]] std::vector<InlineToken> inlineTokens(const std::string_view text) {
            std::vector<InlineToken> tokens;
            std::string plain;
            const auto flush = [&] {
                if (!plain.empty()) {
                    appendTokens(plain, InlineStyle::Normal, tokens);
                    plain.clear();
                }
            };
            std::size_t index = 0;
            while (index < text.size()) {
                if (text[index] == '`') {
                    flush();
                    const std::size_t end = text.find('`', index + 1);
                    if (end == std::string_view::npos) {
                        plain += text.substr(index);
                        break;
                    }
                    appendTokens(text.substr(index + 1, end - index - 1), InlineStyle::Code, tokens);
                    index = end + 1;
                } else if (index + 1 < text.size() && text[index] == '*' && text[index + 1] == '*') {
                    flush();
                    const std::size_t end = text.find("**", index + 2);
                    if (end == std::string_view::npos) {
                        plain += text.substr(index);
                        break;
                    }
                    appendTokens(text.substr(index + 2, end - index - 2), InlineStyle::Bold, tokens);
                    index = end + 2;
                } else {
                    plain += text[index++];
                }
            }
            flush();
            return tokens;
        }

        [[nodiscard]] ImFont *fontFor(const InlineStyle style, ImFont *mono, ImFont *bold) {
            if (style == InlineStyle::Code && mono != nullptr)
                return mono;
            if (style == InlineStyle::Bold && bold != nullptr)
                return bold;
            return nullptr;
        }

        [[nodiscard]] ImVec2 measureText(const std::string_view text, ImFont *font) {
            ImFont *active = font != nullptr ? font : ImGui::GetFont();
            const float size = font != nullptr ? font->LegacySize : ImGui::GetFontSize();
            return active->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data(), text.data() + text.size());
        }

        void drawInline(const std::string_view text, ImFont *mono, ImFont *bold) {
            const std::vector<InlineToken> tokens = inlineTokens(text);
            const float maxX = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
            bool first = true;
            for (const InlineToken &token : tokens) {
                const bool whitespace = std::all_of(token.text.begin(), token.text.end(),
                                                     [](const char c) { return c == ' '; });
                if (first && whitespace)
                    continue;
                ImFont *font = fontFor(token.style, mono, bold);
                const ImVec2 size = measureText(token.text, font);
                if (!first && !whitespace && ImGui::GetCursorScreenPos().x + size.x > maxX) {
                    ImGui::NewLine();
                    first = true;
                    if (whitespace)
                        continue;
                }
                if (!first)
                    ImGui::SameLine(0.0f, 0.0f);
                if (font != nullptr)
                    ImGui::PushFont(font, 0.0f);
                ImGui::TextUnformatted(token.text.data(), token.text.data() + token.text.size());
                if (font != nullptr)
                    ImGui::PopFont();
                first = false;
            }
        }

        void drawHeading(const std::string_view text, const float scale, ImFont *bold) {
            ImGui::PushFont(bold, ImGui::GetFontSize() * scale);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramic));
            ImGui::TextUnformatted(text.data(), text.data() + text.size());
            ImGui::PopStyleColor();
            ImGui::PopFont();
            if (scale >= 1.4f) {
                const ImVec2 min = ImGui::GetItemRectMin();
                const ImVec2 max = ImGui::GetItemRectMax();
                ImGui::GetWindowDrawList()->AddLine({min.x, max.y + 3.0f}, {max.x, max.y + 3.0f},
                                                    theme::u32(theme::kAccent), 2.0f);
                ImGui::Dummy({0.0f, 8.0f});
            } else if (scale >= 1.2f) {
                ImGui::Separator();
            } else {
                ImGui::Dummy({0.0f, 2.0f});
            }
        }

        void drawCodeBlock(const std::string &code, const std::string &language, ImFont *mono) {
            ImGui::PushID(code.data());
            const float copyWidth = ImGui::CalcTextSize("Copy").x + 14.0f;
            if (!language.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::TextUnformatted(language.c_str());
                ImGui::PopStyleColor();
                ImGui::SameLine(0.0f, 8.0f);
            }
            const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - copyWidth;
            ImGui::SameLine(std::max(ImGui::GetCursorPosX(), right));
            if (ImGui::SmallButton("Copy"))
                ImGui::SetClipboardText(code.c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Copy this example to the clipboard.");

            const int lineCount = static_cast<int>(std::count(code.begin(), code.end(), '\n')) + 1;
            const float height = std::min(ImGui::GetTextLineHeightWithSpacing() * lineCount + 14.0f, 360.0f);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec4(theme::kGunmetal0));
            ImGui::BeginChild("##code", {0.0f, height}, ImGuiChildFlags_Borders,
                              ImGuiWindowFlags_HorizontalScrollbar);
            ImGui::PushFont(mono, 0.0f);
            for (const std::string &line : splitLines(code)) {
                const std::string_view trimmed = trimView(line);
                const bool comment = startsWith(trimmed, "--");
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      theme::vec4(comment ? theme::kCeramicFaint : theme::kCeramic));
                ImGui::TextUnformatted(line.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::PopFont();
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::PopID();
            ImGui::Dummy({0.0f, 6.0f});
        }

        [[nodiscard]] std::vector<std::string> tableCells(const std::string_view line) {
            std::string_view text = trimView(line);
            if (!text.empty() && text.front() == '|')
                text.remove_prefix(1);
            if (!text.empty() && text.back() == '|')
                text.remove_suffix(1);
            std::vector<std::string> cells;
            std::size_t start = 0;
            while (start <= text.size()) {
                const std::size_t pipe = text.find('|', start);
                cells.push_back(trim(text.substr(start, pipe == std::string_view::npos
                                                          ? std::string_view::npos : pipe - start)));
                if (pipe == std::string_view::npos)
                    break;
                start = pipe + 1;
            }
            return cells;
        }

        [[nodiscard]] bool separatorRow(const std::vector<std::string> &cells) {
            if (cells.empty())
                return false;
            return std::all_of(cells.begin(), cells.end(), [](const std::string &cell) {
                if (cell.empty())
                    return false;
                return std::all_of(cell.begin(), cell.end(),
                                   [](const char c) { return c == '-' || c == ':' || c == ' '; });
            });
        }

        void drawTable(const std::vector<std::string> &rows, ImFont *mono, ImFont *bold) {
            std::vector<std::vector<std::string>> parsed;
            for (const std::string &row : rows) {
                auto cells = tableCells(row);
                if (!separatorRow(cells))
                    parsed.push_back(std::move(cells));
            }
            if (parsed.empty())
                return;
            std::size_t columns = 0;
            for (const auto &row : parsed)
                columns = std::max(columns, row.size());
            if (columns == 0)
                return;
            ImGui::PushID(rows.data());
            if (ImGui::BeginTable("##table", static_cast<int>(columns),
                                  ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingStretchProp)) {
                for (std::size_t column = 0; column < columns; ++column)
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch);
                for (std::size_t row = 0; row < parsed.size(); ++row) {
                    ImGui::TableNextRow();
                    for (std::size_t column = 0; column < columns; ++column) {
                        ImGui::TableNextColumn();
                        const std::string cell = column < parsed[row].size() ? parsed[row][column] : std::string{};
                        if (row == 0) {
                            ImGui::PushFont(bold, 0.0f);
                            ImGui::TextUnformatted(cell.c_str());
                            ImGui::PopFont();
                        } else {
                            drawInline(cell, mono, bold);
                        }
                    }
                }
                ImGui::EndTable();
            }
            ImGui::PopID();
            ImGui::Dummy({0.0f, 4.0f});
        }

        void drawBullet(const std::string_view text, const bool numbered, const int number,
                        ImFont *mono, ImFont *bold) {
            const float indent = ImGui::GetFontSize() * 1.15f;
            ImGui::Indent(indent);
            const ImVec2 position = ImGui::GetCursorScreenPos();
            if (numbered) {
                const std::string label = std::to_string(number) + ".";
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kAccent));
                ImGui::TextUnformatted(label.c_str());
                ImGui::PopStyleColor();
                ImGui::SameLine(0.0f, 6.0f);
            } else {
                ImGui::GetWindowDrawList()->AddCircleFilled(
                    {position.x - indent * 0.55f, position.y + ImGui::GetTextLineHeight() * 0.55f},
                    2.5f, theme::u32(theme::kAccent));
            }
            drawInline(text, mono, bold);
            ImGui::Unindent(indent);
            ImGui::Dummy({0.0f, 2.0f});
        }

        void drawMarkup(const std::string &body, ImFont *mono, ImFont *bold) {
            const std::vector<std::string> lines = splitLines(body);
            for (std::size_t index = 0; index < lines.size(); ++index) {
                const std::string text = trim(lines[index]);
                if (text.empty()) {
                    ImGui::Dummy({0.0f, 5.0f});
                    continue;
                }
                if (startsWith(text, "```")) {
                    const std::string language = trim(std::string_view{text}.substr(3));
                    std::string code;
                    ++index;
                    while (index < lines.size() && !startsWith(trim(lines[index]), "```")) {
                        code += lines[index];
                        code += '\n';
                        ++index;
                    }
                    if (!code.empty() && code.back() == '\n')
                        code.pop_back();
                    drawCodeBlock(code, language, mono);
                    continue;
                }
                if (startsWith(text, "|")) {
                    std::vector<std::string> rows;
                    while (index < lines.size() && startsWith(trim(lines[index]), "|")) {
                        rows.push_back(trim(lines[index]));
                        ++index;
                    }
                    --index;
                    drawTable(rows, mono, bold);
                    continue;
                }
                if (startsWith(text, "# "))
                    drawHeading(std::string_view{text}.substr(2), 1.55f, bold);
                else if (startsWith(text, "## "))
                    drawHeading(std::string_view{text}.substr(3), 1.25f, bold);
                else if (startsWith(text, "### "))
                    drawHeading(std::string_view{text}.substr(4), 1.05f, bold);
                else if (startsWith(text, "- "))
                    drawBullet(std::string_view{text}.substr(2), false, 0, mono, bold);
                else if (startsWith(text, "> ")) {
                    ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
                    ui::icon(ui::Icon::Info, theme::kAccent);
                    ImGui::SameLine();
                    drawInline(std::string_view{text}.substr(2), mono, bold);
                    ImGui::PopStyleColor();
                    ImGui::Dummy({0.0f, 4.0f});
                } else {
                    bool numbered = false;
                    int number = 0;
                    std::size_t dot = 0;
                    while (dot < text.size() && std::isdigit(static_cast<unsigned char>(text[dot])))
                        ++dot;
                    if (dot > 0 && dot + 1 < text.size() && text[dot] == '.' && text[dot + 1] == ' ') {
                        numbered = true;
                        number = std::stoi(text.substr(0, dot));
                        drawBullet(std::string_view{text}.substr(dot + 2), true, number, mono, bold);
                    } else {
                        drawInline(text, mono, bold);
                        ImGui::Dummy({0.0f, 4.0f});
                    }
                }
            }
        }

        // ---- API pages -------------------------------------------------------

        struct MemberGroups {
            std::vector<const DocMember *> methods;
            std::vector<const DocMember *> properties;
            std::vector<const DocMember *> events;
        };

        [[nodiscard]] MemberGroups groupMembers(const std::vector<DocMember> &members) {
            MemberGroups groups;
            for (const DocMember &member : members) {
                if (member.function)
                    groups.methods.push_back(&member);
                else if (member.type.find("Signal") != std::string::npos)
                    groups.events.push_back(&member);
                else
                    groups.properties.push_back(&member);
            }
            return groups;
        }

        void drawMemberTable(const std::string &label, const std::vector<const DocMember *> &members,
                             ImFont *mono, ImFont *bold) {
            if (members.empty())
                return;
            ImGui::PushID(label.c_str());
            ImGui::PushFont(bold, ImGui::GetFontSize() * 1.05f);
            ImGui::TextUnformatted(label.c_str());
            ImGui::PopFont();
            if (ImGui::BeginTable("##members", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                                       ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.28f);
                ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthStretch, 0.34f);
                ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch, 0.38f);
                ImGui::TableHeadersRow();
                for (const DocMember *member : members) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::PushFont(mono, 0.0f);
                    ImGui::TextUnformatted(member->name.c_str());
                    ImGui::PopFont();
                    if (member->readOnly && ImGui::IsItemHovered())
                        ImGui::SetTooltip("Read-only property.");
                    ImGui::TableNextColumn();
                    ImGui::PushFont(mono, 0.0f);
                    ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
                    if (member->function)
                        ImGui::TextWrapped("%s", member->signature.c_str());
                    else
                        ImGui::TextWrapped("%s%s", member->type.c_str(), member->readOnly ? "  (read-only)" : "");
                    ImGui::PopStyleColor();
                    ImGui::PopFont();
                    ImGui::TableNextColumn();
                    if (member->summary.empty())
                        ImGui::TextDisabled("-");
                    else
                        drawInline(member->summary, mono, bold);
                }
                ImGui::EndTable();
            }
            ImGui::Dummy({0.0f, 6.0f});
            ImGui::PopID();
        }

        void drawClassPage(const Documentation &docs, DocumentationState &state, const DocClass &klass,
                           ImFont *mono, ImFont *bold) {
            drawHeading(klass.name, 1.55f, bold);
            if (!klass.base.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
                ImGui::TextUnformatted("Inherits");
                ImGui::PopStyleColor();
                ImGui::SameLine();
                if (ImGui::SmallButton(klass.base.c_str()))
                    state.openClass(klass.base);
                ImGui::Dummy({0.0f, 2.0f});
            }
            if (std::find(docs.creatableClasses().begin(), docs.creatableClasses().end(), klass.name) !=
                docs.creatableClasses().end()) {
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kSuccess));
                ImGui::TextUnformatted("Creatable with Instance.new");
                ImGui::PopStyleColor();
            }
            drawMarkup(klass.summary, mono, bold);

            const MemberGroups groups = groupMembers(klass.members);
            drawMemberTable("Methods", groups.methods, mono, bold);
            drawMemberTable("Properties", groups.properties, mono, bold);
            drawMemberTable("Events", groups.events, mono, bold);
            if (klass.members.empty())
                ImGui::TextDisabled("No members are declared directly on this class.");

            // Inherited members: walk the chain and leave out anything the
            // current class already declares.
            std::set<std::string> seen;
            for (const DocMember &member : klass.members)
                seen.insert(member.name);
            std::string baseName = klass.base;
            while (!baseName.empty()) {
                const DocClass *base = docs.findClass(baseName);
                if (base == nullptr)
                    break;
                std::vector<const DocMember *> inherited;
                for (const DocMember &member : base->members)
                    if (!seen.contains(member.name)) {
                        inherited.push_back(&member);
                        seen.insert(member.name);
                    }
                if (!inherited.empty()) {
                    ImGui::PushID(base->name.c_str());
                    const std::string header = "Inherited from " + base->name;
                    if (ImGui::CollapsingHeader(header.c_str())) {
                        if (ImGui::SmallButton(("Open " + base->name).c_str()))
                            state.openClass(base->name);
                        drawMemberTable("Members", inherited, mono, bold);
                    }
                    ImGui::PopID();
                }
                baseName = base->base;
            }
        }

        void drawGlobalPage(const DocGlobal &global, ImFont *mono, ImFont *bold) {
            drawHeading(global.name, 1.55f, bold);
            if (!global.summary.empty())
                drawMarkup(global.summary, mono, bold);
            drawCodeBlock(global.declaration, "luau", mono);
            if (!global.members.empty()) {
                std::vector<const DocMember *> members;
                for (const DocMember &member : global.members)
                    members.push_back(&member);
                drawMemberTable("Members", members, mono, bold);
            }
        }

        void drawEnumPage(const DocEnum &enumeration, ImFont *mono, ImFont *bold) {
            drawHeading("Enum." + enumeration.name, 1.55f, bold);
            ImGui::TextDisabled("%zu values", enumeration.values.size());
            if (ImGui::BeginTable("##enumValues", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("Value");
                ImGui::TableSetupColumn("Use");
                ImGui::TableHeadersRow();
                for (const std::string &value : enumeration.values) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::PushFont(mono, 0.0f);
                    ImGui::TextUnformatted(value.c_str());
                    ImGui::PopFont();
                    ImGui::TableNextColumn();
                    ImGui::PushFont(mono, 0.0f);
                    ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
                    ImGui::Text("Enum.%s.%s", enumeration.name.c_str(), value.c_str());
                    ImGui::PopStyleColor();
                    ImGui::PopFont();
                }
                ImGui::EndTable();
            }
        }

        void drawTypePage(const DocTypeAlias &alias, ImFont *mono, ImFont *bold) {
            drawHeading(alias.name, 1.55f, bold);
            if (!alias.summary.empty())
                drawMarkup(alias.summary, mono, bold);
            drawCodeBlock(alias.definition, "luau", mono);
        }

        void drawOverviewPage(const Documentation &docs, DocumentationState &state, ImFont *mono, ImFont *bold) {
            drawHeading("Luau API reference", 1.55f, bold);
            if (!docs.loaded()) {
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kError));
                ImGui::TextWrapped("The Luau definitions could not be loaded.");
                ImGui::PopStyleColor();
                if (!docs.error().empty())
                    ImGui::TextWrapped("%s", docs.error().c_str());
                ImGui::TextWrapped("Guides and tutorials are still available on the Guides tab. "
                                   "Check that YorkEngine.d.luau is beside the editor executable or in the source tree.");
                return;
            }

            std::size_t members = 0;
            for (const DocClass &klass : docs.classes())
                members += klass.members.size();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
            ImGui::TextWrapped("Generated from engine/types/YorkEngine.d.luau, the same definitions the editor's "
                               "Luau analysis loads. Signatures match the VM.");
            ImGui::PopStyleColor();
            ImGui::Dummy({0.0f, 4.0f});
            ImGui::Text("%zu classes   %zu members   %zu globals   %zu enums   %zu types",
                        docs.classes().size(), members, docs.globals().size(),
                        docs.enums().size(), docs.types().size());
            ImGui::Separator();

            const auto topic = [&](const char *id) {
                const DocTopic *page = docs.findTopic(id);
                if (page == nullptr)
                    return;
                if (ImGui::SmallButton(page->title.c_str()))
                    state.openTopic(page->id);
            };
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
            ImGui::TextUnformatted("Guides");
            ImGui::PopStyleColor();
            topic("scripting-runtime");
            ImGui::SameLine();
            topic("conventions");
            ImGui::SameLine();
            topic("cookbook");
            ImGui::SameLine();
            topic("troubleshooting");

            const std::string overview = R"DOC(
## How to read this reference

A class page lists its summary, base class, and members grouped into methods,
properties, and events. Read-only properties are marked. Inherited members are
under a collapsible section; click a base class to follow the chain.

Functions are shown as `Name(args): Return` and are called with `:`, for
example `part:ApplyImpulse(Vector3.new(0, 10, 0))`. Signals are values with
`Connect`; it returns a `Connection` with `Disconnect`.

## Globals and services

`Instance.new(className)` creates a class. `game.World`, `game.Camera`,
`game.InputService`, `game.WindowService`, `game.FileSystem`,
`game.AudioService`/`game.Audio`, `game.UiService`, and `game.SceneService` are
published on `game`. `RunService` is reached through
`game:GetService("RunService")`.

```luau
local run = game:GetService("RunService")
local part = Instance.new("Part")
part.Size = Vector3.new(2, 1, 2)
part.Position = Vector3.new(0, 3, 0)
part.BodyMode = "Dynamic"
part.Parent = game.World

run.Heartbeat:Connect(function(deltaSeconds: number)
    part.Position += Vector3.new(0, deltaSeconds, 0)
end)
```

## Conventions

Angles are radians; lengths are metres; quaternions are `(w, x, y, z)`; asset
strings are stable UUIDs. See **Units and conventions** for the full table.
)DOC";
            drawMarkup(overview, mono, bold);
        }

        // ---- navigation ------------------------------------------------------

        [[nodiscard]] bool modeTab(const char *label, const bool active) {
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, theme::vec4(theme::kAccentWash));
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramic));
            }
            const bool clicked = ImGui::Button(label);
            if (active)
                ImGui::PopStyleColor(2);
            return clicked;
        }

        void drawSearchResults(const Documentation &docs, DocumentationState &state, ImFont *mono, ImFont *bold) {
            ImGui::PushFont(bold, ImGui::GetFontSize() * 1.2f);
            ImGui::Text("Search results for \"%s\"", state.search.c_str());
            ImGui::PopFont();
            ImGui::Separator();
            std::size_t shown = 0;
            const auto room = [&] { return shown < 60; };

            for (const DocTopic &topic : docs.topics()) {
                if (!room() || !docs.topicMatches(topic, state.search))
                    continue;
                ImGui::PushID(topic.id.c_str());
                if (ImGui::Selectable(topic.title.c_str()))
                    state.openTopic(topic.id);
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::TextUnformatted(("Guide / " + topic.category).c_str());
                ImGui::PopStyleColor();
                ImGui::PopID();
                ++shown;
            }
            for (const DocClass &klass : docs.classes()) {
                if (!room() || !docs.classMatches(klass, state.search))
                    continue;
                ImGui::PushID(klass.name.c_str());
                if (ImGui::Selectable(klass.name.c_str()))
                    state.openClass(klass.name);
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::TextUnformatted(klass.base.empty() ? "Luau class" : ("Luau class / extends " + klass.base).c_str());
                ImGui::PopStyleColor();
                ImGui::PopID();
                ++shown;
            }
            for (const DocGlobal &global : docs.globals()) {
                if (!room() || !docs.globalMatches(global, state.search))
                    continue;
                ImGui::PushID(global.name.c_str());
                if (ImGui::Selectable(global.name.c_str()))
                    state.openGlobal(global.name);
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::TextUnformatted("Luau global");
                ImGui::PopStyleColor();
                ImGui::PopID();
                ++shown;
            }
            for (const DocEnum &enumeration : docs.enums()) {
                if (!room() || !containsInsensitive(enumeration.name, state.search))
                    continue;
                ImGui::PushID(enumeration.name.c_str());
                if (ImGui::Selectable(("Enum." + enumeration.name).c_str()))
                    state.openEnum(enumeration.name);
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::TextUnformatted("Luau enum");
                ImGui::PopStyleColor();
                ImGui::PopID();
                ++shown;
            }
            for (const DocTypeAlias &alias : docs.types()) {
                if (!room() || !containsInsensitive(alias.name, state.search) &&
                    !containsInsensitive(alias.definition, state.search))
                    continue;
                ImGui::PushID(alias.name.c_str());
                if (ImGui::Selectable(alias.name.c_str()))
                    state.openType(alias.name);
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
                ImGui::TextUnformatted("Luau type");
                ImGui::PopStyleColor();
                ImGui::PopID();
                ++shown;
            }
            if (shown == 0) {
                ImGui::TextDisabled("No matches. Try a class name, member name, or a shorter word.");
            }
        }

        void drawGuideNavigation(const Documentation &docs, DocumentationState &state) {
            static const char *const categories[]{"Start here", "Engine", "Tutorials", "Examples", "Reference"};
            for (const char *category : categories) {
                std::vector<const DocTopic *> matches;
                for (const DocTopic &topic : docs.topics())
                    if (topic.category == category && docs.topicMatches(topic, state.search))
                        matches.push_back(&topic);
                if (matches.empty())
                    continue;
                if (!ImGui::CollapsingHeader(category, ImGuiTreeNodeFlags_DefaultOpen))
                    continue;
                for (const DocTopic *topic : matches) {
                    const bool active = state.view == DocumentationState::View::Guides && state.topic == topic->id;
                    if (ImGui::Selectable(topic->title.c_str(), active))
                        state.openTopic(topic->id);
                }
            }
        }

        void drawApiNavigation(const Documentation &docs, DocumentationState &state) {
            const bool overview = state.view == DocumentationState::View::Api &&
                                  state.apiKind == DocumentationState::ApiKind::Overview;
            if (ImGui::Selectable("Overview", overview))
                state.openOverview();

            if (ImGui::CollapsingHeader("Globals", ImGuiTreeNodeFlags_DefaultOpen)) {
                for (const DocGlobal &global : docs.globals()) {
                    if (!docs.globalMatches(global, state.search))
                        continue;
                    const bool active = state.view == DocumentationState::View::Api &&
                                        state.apiKind == DocumentationState::ApiKind::Global &&
                                        state.apiName == global.name;
                    if (ImGui::Selectable(global.name.c_str(), active))
                        state.openGlobal(global.name);
                }
            }
            if (ImGui::CollapsingHeader("Enums")) {
                for (const DocEnum &enumeration : docs.enums()) {
                    if (!containsInsensitive(enumeration.name, state.search))
                        continue;
                    const bool active = state.view == DocumentationState::View::Api &&
                                        state.apiKind == DocumentationState::ApiKind::Enum &&
                                        state.apiName == enumeration.name;
                    if (ImGui::Selectable(enumeration.name.c_str(), active))
                        state.openEnum(enumeration.name);
                }
            }
            if (ImGui::CollapsingHeader("Types")) {
                for (const DocTypeAlias &alias : docs.types()) {
                    if (!containsInsensitive(alias.name, state.search) &&
                        !containsInsensitive(alias.definition, state.search))
                        continue;
                    const bool active = state.view == DocumentationState::View::Api &&
                                        state.apiKind == DocumentationState::ApiKind::Type &&
                                        state.apiName == alias.name;
                    if (ImGui::Selectable(alias.name.c_str(), active))
                        state.openType(alias.name);
                }
            }
            if (ImGui::CollapsingHeader("Instance classes", ImGuiTreeNodeFlags_DefaultOpen)) {
                std::vector<const DocClass *> sorted;
                for (const DocClass &klass : docs.classes())
                    if (docs.classMatches(klass, state.search))
                        sorted.push_back(&klass);
                std::sort(sorted.begin(), sorted.end(), [](const DocClass *a, const DocClass *b) {
                    return a->name < b->name;
                });
                for (const DocClass *klass : sorted) {
                    const bool active = state.view == DocumentationState::View::Api &&
                                        state.apiKind == DocumentationState::ApiKind::Class &&
                                        state.apiName == klass->name;
                    if (ImGui::Selectable(klass->name.c_str(), active))
                        state.openClass(klass->name);
                    if (ImGui::IsItemHovered()) {
                        if (!klass->base.empty())
                            ImGui::SetTooltip("%s\nExtends %s", klass->summary.c_str(), klass->base.c_str());
                        else
                            ImGui::SetTooltip("%s", klass->summary.c_str());
                    }
                }
            }
        }

        [[nodiscard]] std::string currentBreadcrumb(const Documentation &docs, const DocumentationState &state) {
            if (state.view == DocumentationState::View::Guides) {
                const DocTopic *topic = docs.findTopic(state.topic);
                return topic != nullptr ? "Guides / " + topic->category + " / " + topic->title : "Guides";
            }
            switch (state.apiKind) {
                case DocumentationState::ApiKind::Overview: return "Luau API / Overview";
                case DocumentationState::ApiKind::Class: return "Luau API / Classes / " + state.apiName;
                case DocumentationState::ApiKind::Global: return "Luau API / Globals / " + state.apiName;
                case DocumentationState::ApiKind::Enum: return "Luau API / Enums / " + state.apiName;
                case DocumentationState::ApiKind::Type: return "Luau API / Types / " + state.apiName;
            }
            return "Luau API";
        }
    }

    // ---- Documentation -------------------------------------------------------

    void Documentation::loadDefinitions(const std::string_view definitions) {
        topics_ = detail::builtinDocumentationTopics();
        classes_.clear();
        globals_.clear();
        types_.clear();
        enums_.clear();
        creatable_.clear();
        loaded_ = false;
        error_.clear();

        if (definitions.empty()) {
            error_ = "YorkEngine.d.luau was not found. Expected it beside the editor executable, "
                     "in $YORK_LUAU_DEFINITIONS, or in engine/types/.";
            return;
        }
        const std::vector<std::string> lines = splitLines(definitions);
        parseClasses(lines, classes_);
        parseGlobals(lines, globals_, enums_);
        parseTypes(lines, types_);
        parseCreatable(lines, creatable_);
        loaded_ = !classes_.empty();
        if (!loaded_)
            error_ = "YorkEngine.d.luau parsed but declared no classes.";
    }

    const DocTopic *Documentation::findTopic(const std::string_view id) const {
        for (const DocTopic &topic : topics_)
            if (topic.id == id)
                return &topic;
        return nullptr;
    }

    const DocClass *Documentation::findClass(const std::string_view name) const {
        for (const DocClass &klass : classes_)
            if (klass.name == name)
                return &klass;
        return nullptr;
    }

    const DocGlobal *Documentation::findGlobal(const std::string_view name) const {
        for (const DocGlobal &global : globals_)
            if (global.name == name)
                return &global;
        return nullptr;
    }

    const DocTypeAlias *Documentation::findType(const std::string_view name) const {
        for (const DocTypeAlias &alias : types_)
            if (alias.name == name)
                return &alias;
        return nullptr;
    }

    const DocEnum *Documentation::findEnum(const std::string_view name) const {
        for (const DocEnum &enumeration : enums_)
            if (enumeration.name == name)
                return &enumeration;
        return nullptr;
    }

    const DocMember *Documentation::findMember(const DocClass &klass, const std::string_view name) const {
        for (const DocMember &member : klass.members)
            if (member.name == name)
                return &member;
        return nullptr;
    }

    bool Documentation::topicMatches(const DocTopic &topic, const std::string_view query) const {
        if (query.empty())
            return true;
        return containsInsensitive(topic.title, query) ||
               containsInsensitive(topic.category, query) ||
               containsInsensitive(topic.body, query);
    }

    bool Documentation::classMatches(const DocClass &klass, const std::string_view query) const {
        if (query.empty())
            return true;
        if (containsInsensitive(klass.name, query) || containsInsensitive(klass.summary, query) ||
            containsInsensitive(klass.base, query))
            return true;
        for (const DocMember &member : klass.members)
            if (containsInsensitive(member.name, query) || containsInsensitive(member.type, query) ||
                containsInsensitive(member.signature, query) || containsInsensitive(member.summary, query))
                return true;
        return false;
    }

    bool Documentation::globalMatches(const DocGlobal &global, const std::string_view query) const {
        if (query.empty())
            return true;
        if (containsInsensitive(global.name, query) || containsInsensitive(global.summary, query) ||
            containsInsensitive(global.declaration, query))
            return true;
        for (const DocMember &member : global.members)
            if (containsInsensitive(member.name, query) || containsInsensitive(member.summary, query))
                return true;
        return false;
    }

    // ---- DocumentationState --------------------------------------------------

    std::string DocumentationState::encode() const {
        if (view == View::Guides)
            return "guide:" + topic;
        switch (apiKind) {
            case ApiKind::Overview: return "api:overview";
            case ApiKind::Class: return "api:class:" + apiName;
            case ApiKind::Global: return "api:global:" + apiName;
            case ApiKind::Enum: return "api:enum:" + apiName;
            case ApiKind::Type: return "api:type:" + apiName;
        }
        return "api:overview";
    }

    void DocumentationState::remember() {
        history.push_back(encode());
        if (history.size() > 64)
            history.erase(history.begin());
    }

    bool DocumentationState::restore(const std::string_view entry) {
        const auto take = [&](const std::string_view prefix) {
            return std::string{entry.substr(prefix.size())};
        };
        if (startsWith(entry, "guide:")) {
            view = View::Guides;
            topic = take("guide:");
            return true;
        }
        if (entry == "api:overview") {
            view = View::Api;
            apiKind = ApiKind::Overview;
            apiName.clear();
            return true;
        }
        if (startsWith(entry, "api:class:")) {
            view = View::Api;
            apiKind = ApiKind::Class;
            apiName = take("api:class:");
            return true;
        }
        if (startsWith(entry, "api:global:")) {
            view = View::Api;
            apiKind = ApiKind::Global;
            apiName = take("api:global:");
            return true;
        }
        if (startsWith(entry, "api:enum:")) {
            view = View::Api;
            apiKind = ApiKind::Enum;
            apiName = take("api:enum:");
            return true;
        }
        if (startsWith(entry, "api:type:")) {
            view = View::Api;
            apiKind = ApiKind::Type;
            apiName = take("api:type:");
            return true;
        }
        return false;
    }

    void DocumentationState::openTopic(std::string id) {
        if (view == View::Guides && topic == id) {
            search.clear();
            scrollTop = true;
            return;
        }
        remember();
        view = View::Guides;
        topic = std::move(id);
        search.clear();
        scrollTop = true;
    }

    void DocumentationState::openOverview() {
        if (view == View::Api && apiKind == ApiKind::Overview) {
            search.clear();
            scrollTop = true;
            return;
        }
        remember();
        view = View::Api;
        apiKind = ApiKind::Overview;
        apiName.clear();
        search.clear();
        scrollTop = true;
    }

    void DocumentationState::openClass(std::string name) {
        if (view == View::Api && apiKind == ApiKind::Class && apiName == name) {
            search.clear();
            scrollTop = true;
            return;
        }
        remember();
        view = View::Api;
        apiKind = ApiKind::Class;
        apiName = std::move(name);
        search.clear();
        scrollTop = true;
    }

    void DocumentationState::openGlobal(std::string name) {
        if (view == View::Api && apiKind == ApiKind::Global && apiName == name) {
            search.clear();
            scrollTop = true;
            return;
        }
        remember();
        view = View::Api;
        apiKind = ApiKind::Global;
        apiName = std::move(name);
        search.clear();
        scrollTop = true;
    }

    void DocumentationState::openEnum(std::string name) {
        if (view == View::Api && apiKind == ApiKind::Enum && apiName == name) {
            search.clear();
            scrollTop = true;
            return;
        }
        remember();
        view = View::Api;
        apiKind = ApiKind::Enum;
        apiName = std::move(name);
        search.clear();
        scrollTop = true;
    }

    void DocumentationState::openType(std::string name) {
        if (view == View::Api && apiKind == ApiKind::Type && apiName == name) {
            search.clear();
            scrollTop = true;
            return;
        }
        remember();
        view = View::Api;
        apiKind = ApiKind::Type;
        apiName = std::move(name);
        search.clear();
        scrollTop = true;
    }

    void DocumentationState::back() {
        if (history.empty())
            return;
        const std::string entry = history.back();
        history.pop_back();
        if (restore(entry)) {
            search.clear();
            scrollTop = true;
        }
    }

    // ---- panel ---------------------------------------------------------------

    void drawDocumentation(const Documentation &docs, DocumentationState &state,
                           ImFont *monoFont, ImFont *boldFont) {
        if (modeTab("Guides", state.view == DocumentationState::View::Guides))
            state.view = DocumentationState::View::Guides;
        ImGui::SameLine();
        if (modeTab("Luau API", state.view == DocumentationState::View::Api)) {
            state.view = DocumentationState::View::Api;
            if (state.apiName.empty() && state.apiKind == DocumentationState::ApiKind::Overview)
                state.openOverview();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ui::filterField("##docsSearch", state.search, "Search guides and Luau API");

        const float navWidth = std::clamp(ImGui::GetContentRegionAvail().x * 0.3f, 190.0f, 330.0f);
        ImGui::BeginChild("##docsNav", {navWidth, 0.0f}, ImGuiChildFlags_Borders);
        if (state.view == DocumentationState::View::Guides)
            drawGuideNavigation(docs, state);
        else
            drawApiNavigation(docs, state);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##docsPage", {0.0f, 0.0f}, ImGuiChildFlags_None);
        if (state.scrollTop) {
            ImGui::SetScrollY(0.0f);
            state.scrollTop = false;
        }

        if (!state.search.empty()) {
            drawSearchResults(docs, state, monoFont, boldFont);
            ImGui::EndChild();
            return;
        }

        if (!state.history.empty()) {
            if (ImGui::SmallButton("< Back"))
                state.back();
            ImGui::SameLine();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
        ImGui::TextUnformatted(currentBreadcrumb(docs, state).c_str());
        ImGui::PopStyleColor();
        ImGui::Separator();

        if (state.view == DocumentationState::View::Guides) {
            const DocTopic *topic = docs.findTopic(state.topic);
            if (topic == nullptr) {
                topic = docs.findTopic("welcome");
                state.topic = "welcome";
            }
            if (topic != nullptr)
                drawMarkup(topic->body, monoFont, boldFont);
        } else {
            switch (state.apiKind) {
                case DocumentationState::ApiKind::Overview:
                    drawOverviewPage(docs, state, monoFont, boldFont);
                    break;
                case DocumentationState::ApiKind::Class: {
                    const DocClass *klass = docs.findClass(state.apiName);
                    if (klass != nullptr)
                        drawClassPage(docs, state, *klass, monoFont, boldFont);
                    else
                        drawOverviewPage(docs, state, monoFont, boldFont);
                    break;
                }
                case DocumentationState::ApiKind::Global: {
                    const DocGlobal *global = docs.findGlobal(state.apiName);
                    if (global != nullptr)
                        drawGlobalPage(*global, monoFont, boldFont);
                    else
                        drawOverviewPage(docs, state, monoFont, boldFont);
                    break;
                }
                case DocumentationState::ApiKind::Enum: {
                    const DocEnum *enumeration = docs.findEnum(state.apiName);
                    if (enumeration != nullptr)
                        drawEnumPage(*enumeration, monoFont, boldFont);
                    else
                        drawOverviewPage(docs, state, monoFont, boldFont);
                    break;
                }
                case DocumentationState::ApiKind::Type: {
                    const DocTypeAlias *alias = docs.findType(state.apiName);
                    if (alias != nullptr)
                        drawTypePage(*alias, monoFont, boldFont);
                    else
                        drawOverviewPage(docs, state, monoFont, boldFont);
                    break;
                }
            }
        }
        ImGui::EndChild();
    }
}
