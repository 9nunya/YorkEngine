#include "editor/documentation.hxx"

namespace york::editor::detail {
    // Hand-written guides. The Luau API reference is generated separately from
    // YorkEngine.d.luau, so this file covers how the engine works and how to
    // use it, while the definitions remain the source of truth for signatures.
    std::vector<DocTopic> builtinDocumentationTopics() {
        return {
            {
                "welcome", "Welcome to YorkEditor", "Start here",
                R"DOC(# Welcome to YorkEditor

YorkEditor is a Studio-shaped host around one YorkEngine. It edits the same
World, simulation, renderer, and Luau VM that a built game runs, so what you
see in Play is what ships.

This Documentation panel is always one key away: press **F1** anywhere. It
opens on the page that matches what you are doing. With an Instance selected,
F1 opens that class's Luau reference. While a script is open, F1 opens the
scripting guide. With nothing selected, it opens this page.

## What is in here

- **Guides** explain the editor and the engine: the frame loop, scenes,
  scripting, physics, rendering, assets, animation, audio, UI, terrain, and
  building.
- **Tutorials** walk through a first project, a scene, a character controller,
  physics, animation, audio, UI, and terrain, with runnable Luau.
- **Examples** is a cookbook of short, copyable snippets.
- **Reference** covers units and conventions, keyboard shortcuts, the Luau API
  browser, and common errors.
- The **Luau API** tab is generated from `engine/types/YorkEngine.d.luau`:
  every class, property, method, signal, global, enum, and type the VM exposes.

## The shortest useful loop

1. **File > New Project** creates a folder with `src/main.luau`.
2. Write Luau, or insert parts and scenes in the editor.
3. Press **F5** to Play. Press **Shift+F5** to Stop; the scene returns to its
   pre-play state.
4. Press **Ctrl/Cmd+B** to build a standalone Release game.

## Where to go next

- New to the editor: **Editor tour**.
- New to York's Luau: **Scripting runtime**, then the **Luau API** tab.
- Want to make something move: **Physics**, then **Character controller**.
- Looking for a specific call: type in the search box above, or use the
  **Luau API** tab.
)DOC"
            },
            {
                "editor-tour", "Editor tour", "Start here",
                R"DOC(# Editor tour

The shell follows the layout Studio users expect (design note D12), but the
skin and the engine are York's own.

## Panels

| Panel | What it is for |
|---|---|
| Asset Manager | `src/` scripts and imported `assets/`; import, preview, reimport |
| Animation | author and edit keyframe clips, scrub, and preview on scene rigs |
| Explorer | the World tree plus the flat `Scripts` service |
| Properties | reflected properties of the selection; edits are undoable |
| Viewport | the live scene, gizmos, terrain brush, debug draw |
| World Tools | add/select Terrain, Forest, Grass, Sky, atmosphere, effects |
| Output | engine and script messages; clickable `file.luau:line` links |
| Debugger | call stack, locals, watches, breakpoints |
| Debug Console | evaluate an expression in a paused script frame |
| Documentation | this panel |

Close a panel with its title-bar button; it hides, it is not destroyed. Reopen
it from **Window**, or from **View > Panels** in the ribbon. **Window > Reset
Layout** restores the default arrangement. Panel visibility and the dock layout
are per-user editor state, never saved into a project.

## Commands and the ribbon

Menu items, ribbon buttons, and shortcuts all run the same command with one
enabled state. Hover a ribbon button for its explanation and shortcut (D11).
The ribbon tabs are **Home**, **Model**, **Test**, and **View**.

## Selecting and transforming

- Click an Instance in the viewport or Explorer. Ctrl/Cmd-click adds to the
  selection; Shift-click selects a range in the Explorer.
- **1** Select, **2** Move, **3** Rotate, **4** Scale.
- Drag an axis or ring. Snap is configured in the ribbon; **Ctrl/Cmd+L**
  toggles local-space axes.
- Drag in the Explorer to reparent. Drag a model from the Asset Manager into
  the viewport to place it.
- **Ctrl/Cmd+D** duplicates, **Delete** removes, **Ctrl/Cmd+G** groups into a
  Model, **Ctrl/Cmd+U** ungroups, **F2** renames.
- **Ctrl/Cmd+Z** and **Ctrl/Cmd+Shift+Z** undo and redo whole-scene snapshots.

## Test modes

- **Play (F5)** runs physics and every script in the docked viewport.
- **Run (F8)** runs physics only, with the edit camera kept. No scripts run.
- **Pause (F6)** freezes either mode; you can still inspect.
- **Stop (Shift+F5)** restores the pre-play scene and resets the script VM.

## Files and recovery

**Ctrl/Cmd+S** saves the focused script, or the scene when no script has
focus. **Ctrl/Cmd+Shift+S** saves everything. Autosave writes recovery copies
under `.york/recovery/`; it never overwrites your files. On the next open,
Restore, Keep Both, or Discard is your choice.

## Docs everywhere

**F1** is context-sensitive. The **Docs** button in Properties opens the
selected class. The Explorer and Asset Manager context menus link to the
relevant guide. The Home screen has direct links to the guides and the Luau
API reference.
)DOC"
            },
            {
                "project-layout", "Projects, files, and assets", "Start here",
                R"DOC(# Projects, files, and assets

A York project is an ordinary folder. The editor and the player read the same
files; there is no hidden database.

```text
MyGame/
  MyGame.yorkproj          manifest: name, entry script, startup scene, asset roots
  src/
    main.luau              entry script, run when the game starts
    player.luau            a module: require("player")
    combat/hitbox.luau     require("combat/hitbox")
  scenes/
    Arena.yorkscene        an authored scene
  assets/
    source/
      robot.glb
      robot.glb.yorkasset  stable-ID sidecar, committed with the source
      step.wav
      step.wav.yorkasset
  .york/                   generated recovery/build data, gitignored
```

## The manifest

`project.yorkproj` is versioned JSON. Paths are relative to the manifest and
may not be absolute, contain `..`, or escape through a symlink. `entryScript`
is required; `startupScene` is optional. A scene-less project is valid: the
World starts empty and `main.luau` builds it.

## Scripts and require

`require("player")` loads `src/player.luau`. The name is relative to `src/`
and may not leave it. Modules are cached by canonical path; a cyclic require
is an error. A module may return a table, or nothing (it still runs once).

Script context is a property of the script, declared in its first lines:

```luau
--!context server
```

`shared` (the default), `server`, and `client` say which launch a script
belongs to. A local game runs all three in one process. Builds can exclude
contexts without touching the code.

## Assets are IDs, not paths

Every imported source gets a UUID in a `.yorkasset` sidecar. Scenes and Luau
refer to that ID. Move or rename the source and its sidecar together; the ID
survives. A copy is a new asset with a new ID. The Asset Manager shows the ID,
type, hash, and scene references, and Reimport keeps the ID while refreshing
the data.

Use the ID where the API expects an asset:

```luau
part.MeshAsset = "6f0c0f4e-..."          -- glTF/OBJ mesh
sound.SoundAsset = "a41d..."             -- audio file
label.Image = "9b2e..."                  -- image file
animator:LoadAnimation("6f0c0f4e-...#Walk")
```

Asset completion inside Luau buffers suggests registered IDs, filtered by the
site (`MeshAsset`, `SoundAsset`, `Image`, `LoadAnimation`).

## Scenes

Scenes live in `scenes/` and use the same serializer as the runtime. **File >
New Scene** starts an in-memory scene; nothing touches disk until Save. **File >
Use as Startup Scene** makes a built game load it before `main.luau`. From
Luau, `game.SceneService:LoadScene("Arena")` replaces the World at the end of
the frame; engine-owned objects (observer and default camera) survive.

## Building

**Build (Ctrl/Cmd+B)** stages a standalone Release game: the `york-player`
runtime, scripts, assets, scenes, and shaders. Play uses the open scene; save
before building so the built game sees your edits.
)DOC"
            },
            {
                "engine-overview", "Engine overview", "Engine",
                R"DOC(# Engine overview

York is layered so the editor is a host, not a second engine.

| Layer | Responsibility |
|---|---|
| `engine/` | World and Instances, physics, scripting, animation, audio, UI, project and scene formats |
| `visual/` | Vulkan renderer: meshes, materials, lights, shadows, sky, post effects |
| `york-ui/` | reusable ImGui runtime: docking, theme tokens, widgets, Luau syntax definition |
| `editor/` | YorkEditor panels, commands, adapters, and the host frame loop |
| `game/` | the `york-player` runtime, sample projects, probes |
| `lsp/` | optional standalone language server for external editors |

## One Engine

`Engine` owns the window, the VisualEngine, the authoritative `World`, the
physics `Simulation`, the animation system, the audio service, the services
published to Luau, and one `LuauRuntime`. Opening a project does not create a
second engine; the editor points the existing one at a new module root and
file sandbox.

`Engine::run()` is the standalone-player convenience loop. YorkEditor owns its
own loop and calls `step()` and `render()` explicitly, which is what makes
Play, Run, Pause, and Stop possible.

## What a frame does

In a player:

1. Poll window events and update input.
2. Advance the simulation in fixed steps.
3. Update animation, fluids, audio, and UI.
4. Dispatch `PreSimulation` / `PostSimulation` per fixed tick and `Heartbeat`
   once per frame.
5. Render the World from the observer's camera.

In the editor, Play adds the game step around the same systems; Run simulates
without scripts; Pause freezes the step but keeps rendering UI; Stop restores
the pre-play scene snapshot and throws away the script VM.

## The World is the truth

There is exactly one `World`, owned by `Engine`. Instances own their children;
parent links are non-owning. A scene never owns or copies a World: it is a
versioned description that is parsed into Instances and replace-loaded under
the World. Engine-owned objects (the observer and default camera) live outside
replaceable content.

## Units and axes

Metres, kilograms, seconds, and radians. Forces are newtons, torque newton
metres, impulses newton seconds. Y is up; gravity defaults to `(0, -9.81, 0)`.
Quaternions are `(w, x, y, z)` and normalize on construction.

## Determinism

Physics uses a fixed timestep and substeps, so the same inputs produce the
same simulation regardless of frame rate. The scalar reference path is used
when the worker count is one; the parallel solver splits independent contacts
without changing the fixed tick. Gameplay should apply forces in
`PreSimulation` and read results in `Heartbeat`.

## Scripting is one VM per launch

The VM is sandboxed, has a wall-clock budget per top-level execution, and
publishes services before the first script runs. `require()` is rooted at
`src/` and cannot escape it. Stop resets the VM; the World survives.

## Rendering is one pass around the World

The VisualEngine builds a render snapshot from the World: mesh items, instanced
landscape batches, lights, sky, vignettes, post settings, and UI draw data. The
editor renders that snapshot into an offscreen target and displays it in the
Viewport panel, then draws ImGui over the frame.
)DOC"
            },
            {
                "scene-model", "Scenes, Instances, and transforms", "Engine",
                R"DOC(# Scenes, Instances, and transforms

Everything in a game is an `Instance` in one tree rooted at `game.World`.
Instances have a `Name`, a `Parent`, children, and class-specific properties.
`Instance.new("Part")` creates one; assigning `Parent` inserts it.

## Positional Instances

`Part`, `MeshPart`, `Camera`, `Attachment`, and `Light` are positional. Their
`Position` and `PFrame` are local to the nearest positional ancestor, not
always the World. `WorldPFrame` is the computed frame in the World.

```luau
local part = Instance.new("Part")
part.Name = "Crate"
part.Size = Vector3.new(2, 2, 2)
part.Position = Vector3.new(0, 3, 0)
part.Parent = game.World

print(part.WorldPFrame.Position)
```

A `PFrame` is a position plus rotation. Quaternions are `(w, x, y, z)`.
`PFrame.new(position, rotation)` accepts either part; omitted values are zero
and identity.

```luau
local frame = PFrame.new(
    Vector3.new(0, 2, 0),
    Quaternion.fromEuler(math.rad(45), 0, 0)
)
part.PFrame = frame
```

## Models group, they do not position

A `Model` is a non-positional group. Its children keep their own frames.
`WorldPivot` is the pivot: the `PrimaryPart` frame when set, otherwise the
centre of the first parts added. `PivotTo` moves every positional descendant so
the pivot lands on a new frame; `MoveTo` and `TranslateBy` are conveniences.

```luau
local model = Instance.new("Model")
model.Name = "CrateStack"
for index = 1, 3 do
    local crate = Instance.new("Part")
    crate.Size = Vector3.new(1, 1, 1)
    crate.Position = Vector3.new(0, index, 0)
    crate.Parent = model
end
model.Parent = game.World
model:PivotTo(PFrame.new(Vector3.new(10, 0, 0)))
```

## Scenes

A `.yorkscene` is JSON with explicit reflected properties, stable asset IDs, and
document-local reference IDs. It never contains raw memory, GPU handles, live
connections, or solver state. Loading parses and validates the whole document
before touching the World, so a bad scene leaves the current World intact.

- **File > New Scene** starts empty; save writes `scenes/<name>.yorkscene`.
- **File > Use as Startup Scene** makes players load it before `main.luau`.
- `game.SceneService:LoadScene("Arena")` replace-loads a saved scene at the end
  of the frame. Invalid names and missing files raise a script error; malformed
  scenes log an error and keep the current World.
- The observer and default camera are engine-owned and survive replacement.

## Parenting and lifetime

Destroying an Instance destroys its descendants. Connections to a destroyed
Instance stop firing. Reparenting fires `AncestryChanged` once with the old and
new parents; `DescendantReparenting` lets observers tell a move from a removal.
Event callbacks are synchronous, so keep them short and do not assume the tree
is unchanged after an event you fired.

## Editor vs runtime

The editor uses the same reflection registry and the same scene codec as the
runtime. Property edits, gizmo drags, and undo all route through the same
setters Luau uses. Play snapshots the scene, runs the game, and Stop restores
the snapshot, so testing never silently rewrites authored content.
)DOC"
            },
            {
                "scripting-runtime", "Scripting runtime", "Engine",
                R"DOC(# Scripting runtime

York games are Luau. The VM is embedded in the engine, sandboxed, and bound to
the same Instances, services, and events the editor edits.

## Entry point and modules

`src/main.luau` runs when a game starts. Other files are modules:

```luau
-- src/util.luau
local util = {}

function util.clamp01(value: number): number
    return math.clamp(value, 0, 1)
end

return util
```

```luau
-- src/main.luau
local util = require("util")
print(util.clamp01(1.5))
```

`require("combat/hitbox")` loads `src/combat/hitbox.luau`. Names are relative to
`src/`, may not be absolute or contain `..`, and may not escape `src/` through a
symlink. Modules are cached by canonical path; a cycle is an error. A module
that returns nothing is still executed once.

## Run contexts

The first lines of a script may declare its responsibility:

```luau
--!context server
```

- `shared` (default): runs in every launch; safe for modules.
- `server`: authoritative game state; runs in a server or local launch.
- `client`: input and presentation; runs in a client or local launch.

A local game runs all contexts in one process and one VM. A required module
whose context is excluded fails the require, so a server-only run cannot pull
in client logic by accident. New scripts created in the editor can stamp the
directive for you.

## Services

Services are published on `game` before the first script executes. The globals
`game.World`, `game.Camera`, `game.InputService`, `game.WindowService`,
`game.FileSystem`, `game.AudioService` (also `game.Audio`), `game.UiService`,
and `game.SceneService` are available. `RunService` is reached through
`game:GetService("RunService")`, which also accepts the other service names.

```luau
local run = game:GetService("RunService")
local input = game:GetService("InputService")
```

## Events

Signals are synchronous. `Connect` returns a `Connection` with `Connected` and
`Disconnect`.

```luau
local connection = run.Heartbeat:Connect(function(deltaSeconds: number)
    -- presentation work
end)

connection:Disconnect()
```

Order matters:

- `PreSimulation` fires once per fixed physics tick, before the solver.
- `PostSimulation` fires after the solver and writeback.
- `Heartbeat` fires once per rendered frame, after physics, with real time.

Apply forces and set kinematic targets in `PreSimulation`; read final poses,
update cameras, and animate presentation in `Heartbeat`. `RunService:SetTimeScale`
scales simulated time; `Heartbeat` still receives real time.

## Lifecycle and errors

The VM is created when a game launches. Editor Stop throws it away and builds a
fresh one; every connection, task, and module cache dies with it, while the
World stays. Script errors are reported to Output with a `file:line` reference
and disable the failing connection. A per-execution wall-clock budget stops
runaway loops.

`task.spawn`, `task.defer`, `task.delay`, `task.wait`, `task.cancel`,
`task.synchronize`, and `task.desynchronize` are available. Use `task.wait()`
inside long loops instead of blocking the frame.

## Debugging

The editor's Luau language service is the same Luau revision the VM runs. It
loads `YorkEngine.d.luau`, so diagnostics, completion, and hover match runtime
behaviour. Click left of a line number to set a breakpoint, then Play. Use F9
to continue, F10 step over, F11 step into, Shift+F11 step out. The Debug
Console evaluates in the paused frame with locals visible.

## Type checking

The definitions file marks the API as `Strict`. `--!strict` at the top of a
script gives full checking; `--!nonstrict` relaxes inference. The editor's
diagnostics come from `Luau.Analysis`, not a separate language server, so they
answer in-process and follow unsaved buffer content.
)DOC"
            },
            {
                "physics", "Physics", "Engine",
                R"DOC(# Physics

York's physics is a fixed-timestep rigid-body solver. The default tick is
`1/300 s` with 8 substeps and 16 solver iterations, capped at 16 steps per
frame. Gameplay code never chooses the tick; it applies forces and reads the
result.

## Bodies

A `Part` or `MeshPart` is a body. `BodyMode` is `"Static"`, `"Dynamic"`, or
`"Kinematic"`.

- **Static** never moves; infinite mass.
- **Dynamic** is moved by gravity, contacts, forces, and impulses.
- **Kinematic** moves to a target and pushes dynamic bodies; it is not pushed
  back.

```luau
local floor = Instance.new("Part")
floor.Size = Vector3.new(40, 1, 40)
floor.Position = Vector3.new(0, -0.5, 0)
floor.Parent = game.World

local ball = Instance.new("Part")
ball.Shape = "Ball"
ball.Size = Vector3.new(1, 1, 1)
ball.Position = Vector3.new(0, 6, 0)
ball.BodyMode = "Dynamic"
ball:SetDamping(0.1, 0.2)
ball.Parent = game.World
```

`Size` is metres. A `Capsule` runs along local Y; its size is
`(diameter, cylindrical segment length, diameter)`, with round caps extending
beyond the segment. `Cylinder` and `Ball` use the same size vector convention.

## Mass, friction, and damping

`SetMass(mass)` sets the body's mass; the inertia tensor follows the shape.
`Friction` is a surface property; a contact uses the geometric mean of both
surfaces. `SetDamping(linear, angular)` removes velocity over time. Use
`SetContinuousCollision(true)` for fast, small bodies that must not tunnel.

## Impulses and forces

```luau
part:ApplyImpulse(Vector3.new(0, 8, 0))
part:ApplyForce(Vector3.new(10, 0, 0), part.Position)
```

`ApplyImpulse` changes velocity immediately. `ApplyForce` persists for one
fixed tick and is applied at a world point. The optional world point creates
torque; omit it to push through the centre of mass.

## Collision groups

Parts with the same non-zero `CollisionGroup` never collide with one another.
This is how a ragdoll's own limbs overlap without fighting.

```luau
for _, limb in character:GetDescendants() do
    if limb:IsA("Part") then
        limb.CollisionGroup = 7
    end
end
```

Group `0` collides normally. A group does not change how the part collides
with other groups; it only excludes members of the same group.

## Raycasts and contacts

```luau
local hit = game.World:Raycast(
    origin,
    direction,
    100,
    character
)
if hit then
    print(hit.Position, hit.Normal, hit.Distance, hit.Instance)
end
```

`Raycast` returns the first hit or nil. The ignored Instance and its
descendants are skipped. `GetContacts(minimumImpulse)` returns body pairs the
solver held apart during the last fixed tick, with the normal impulse summed
over substeps and contact points; the normal points from A to B. A second
argument, a part or a `CollisionGroup` number, returns only the pairs with
that part, or a part of that group, in them.

## Constraints

Constraints join two `Attachment`s. Put an attachment on each part at the
joint location, assign `AttachmentA` and `AttachmentB`, set limits or motors,
then parent the constraint to the World.

| Constraint | Use |
|---|---|
| `WeldConstraint` | rigid join |
| `BallSocketConstraint` | ball joint with swing/twist limits |
| `HingeConstraint` | one rotational axis, optional motor |
| `PrismaticConstraint` | one translational axis, optional motor |
| `SpringConstraint` | spring along the attachment axis |
| `MotorConstraint` | drives one attachment frame toward a target |

`SetBreakThresholds(force, torque)` breaks a constraint past a load and fires
`Broken`. `CollideConnected` controls whether the joined bodies still collide.

## Determinism and performance

The fixed tick makes physics independent of frame rate. The solver is
parallel when more than one worker is configured; the scalar path is the
reference. Keep gameplay forces in `PreSimulation`, keep mesh and UI work out
of it, and use the editor's physics debug draw (Viewport HUD) to inspect
shapes, contacts, joints, centre of mass, and velocity.
)DOC"
            },
            {
                "rendering", "Rendering", "Engine",
                R"DOC(# Rendering

York renders with Vulkan through `visual/`. The engine builds a render snapshot
from the World; the renderer consumes it. Gameplay never talks to Vulkan.

## What is drawn

- `Part` primitives (box, cylinder, ball, capsule) with the built-in material
  library or a per-part colour and roughness override.
- `MeshPart` meshes, including CPU-skinned meshes posed by `Animator`.
- `Light` instances, the sun/moon, shadows, and the environment sky.
- `Terrain`, `Forest` (instanced LOD trees), and `Grass`.
- `Fluid` liquids, simulated on the GPU.
- Screen-space effects and `Vignette` overlays.
- In-game UI from `ScreenGui` and its descendants.

## Materials and colour

`Part.Color` tints the material; white leaves it unchanged.
`RoughnessOverride` of `-1` uses the material, otherwise `0..1`.
`MeshPart.Color` and `RoughnessOverride` work the same way for imported meshes.
The material library is built in; scripts choose a material by name through the
reflected property.

## Lights and environment

Add a `Light` anywhere positional; the engine gathers lights per frame. Sky,
Atmosphere, and Clouds are authored as World instances and edited in World
Tools. Atmosphere and clouds require a Sky. The first enabled instance of each
post-effect class applies.

A `Light` with shadows on throws them from everything in the World, characters
included. Sixteen lamps share the shadow map; still scenery is kept between
frames, so only what moves costs anything each frame.

`Atmosphere` also sets the weather near the ground:

| Property | Effect |
|---|---|
| `LampGlow` | haze lit by nearby lamps; it also hides what is behind it |
| `Wetness` | 0 dry to 1 soaked: darker, shinier ground with puddles |
| `Rain` | ripples in the puddles |

`LightProbes` holds light baked offline that has bounced off the scenery, in
its `Data` property as base64 text. `Strength` scales it, and one volume
applies at a time. It lights moving things as well as the scenery around them.

## Post effects

| Class | Effect |
|---|---|
| `BloomEffect` | glow and spread |
| `ExposureEffect` | eye-like auto exposure or fixed compensation |
| `SunRaysEffect` | shafts through gaps |
| `DepthOfFieldEffect` | focus blur with optional autofocus |
| `AmbientOcclusionEffect` | contact darkening |
| `MotionBlurEffect` | shutter blur from the camera and from moving things |
| `FilmEffect` | film highlights, grade and grain |
| `Vignette` | edge tint, radius, softness, blur |

```luau
local bloom = Instance.new("BloomEffect")
bloom.Intensity = 0.35
bloom.Size = 0.4
bloom.Parent = game.World
```

## The editor viewport

The editor renders the scene into an offscreen target and displays it as an
ImGui image. The Viewport panel owns the edit camera in Edit and Run modes; in
Play the game's observer camera is used. Viewport HUD toggles (View ribbon or
the HUD) draw collision shapes, contacts, joints, centre of mass, and velocity
without affecting the built game.

## Performance

The renderer snapshots mutable data before submitting it, so simulation and
rendering can overlap in the player. Instanced landscape batches keep forests
and grass cheap. Large `Fluid` particle counts and high-density grass are the
usual fill-rate costs; lower `Density`, `Radius`, or `MaxParticles` first.

## Camera

`game.Camera` is the observer's camera. It is positional: set `PFrame`,
`Position`, or `FieldOfView`. The first enabled `Camera` in the World can become
the observer's current camera; the editor's Play mode uses it. In Edit and Run,
the detached edit camera is used so moving the scene camera does not fight the
editor.
)DOC"
            },
            {
                "assets", "Assets and stable IDs", "Engine",
                R"DOC(# Assets and stable IDs

Assets are source files plus a `.yorkasset` sidecar. The sidecar holds a UUID;
that ID, not the path, is what scenes and scripts reference.

## Importing

Use **Asset Manager > Import...** (Ctrl/Cmd+I) or drop files on the window.
Supported sources:

| Type | Extensions |
|---|---|
| Models | `.gltf`, `.glb`, `.obj` |
| Images | `.png`, `.jpg`, `.jpeg`, `.tga`, `.bmp` |
| Audio | `.wav`, `.ogg`, `.mp3`, `.flac` |
| Fonts | `.ttf`, `.otf` |

Imports copy into `assets/source/` and register a sidecar. glTF `.bin` and OBJ
`.mtl` siblings are brought along. Duplicate names get a numeric suffix.

## Identity rules

- Move or rename a source and its sidecar together; the ID survives.
- Copying a source to make a distinct asset requires a new ID.
- Duplicate IDs are errors; the scanner does not silently reassign one.
- A missing source or sidecar is reported.
- Reimport keeps the ID and refreshes the derived data; MeshParts using it are
  repointed automatically.

## Using an asset

```luau
local mesh = Instance.new("MeshPart")
mesh.MeshAsset = "6f0c0f4e-..."          -- glTF/OBJ
mesh.Parent = game.World

local sound = Instance.new("Sound")
sound.SoundAsset = "a41d..."             -- audio
sound.Parent = mesh

label.Image = "9b2e..."                  -- image
label.Font = "f17a..."                   -- TTF/OTF
animator:LoadAnimation("6f0c0f4e-...#Walk")
```

`MeshAsset` may also use `"<id>#<mesh index>"` for a file with several meshes.
Animation clips use `"<id>#<clip name>"` or `"<id>#<index>"`; the bare ID is
the file's first clip. An authored `.yorkanim` clip is a regular project asset:
the editor saves it with an ID, and `LoadAnimation("<id>")` loads it directly.

Asset completion in Luau buffers suggests IDs at those sites and filters by a
source filename or ID prefix. The Asset Manager shows each ID beside its file.

## Previews

Select an asset to inspect it. Models show a rotatable wireframe and optional
rest-pose rig, with joint and animation metadata. Images show a preview. Audio
shows format information and can be played without starting the game. Fonts are
validated. Authored clips show their name, duration, channels, and rest poses;
**Edit animation** opens the clip in **Create / Edit**. Motion databases show
their joint, frame, and range counts; **View / edit motion database** opens
them in **Motion databases**.

## In builds

Registered images, meshes, audio, fonts, and authored animation clips are
packed with the game. A built game resolves IDs from its pack, not from
`assets/source/`; scripts never need
to know the difference. Deleting generated `.york/` data does not change IDs.
)DOC"
            },
            {
                "animation", "Animation", "Engine",
                R"DOC(# Animation

York animates skinned meshes with CPU skinning. A rigged glTF imported as a
`MeshPart` keeps its skeleton; an `Animator` under it plays clips. Clips can be
imported with the model or authored in the editor and saved as project assets.

## Setup

1. Import a rigged glTF in Asset Manager.
2. Place it in the scene; the model's meshes become `MeshPart`s.
3. Add an `Animator` under the MeshPart.
4. Load a clip by asset ID and play it.

```luau
local animator = Instance.new("Animator")
animator.Parent = mesh

local walk = animator:LoadAnimation("6f0c0f4e-...#Walk")
walk.Looped = true
walk.Priority = Enum.AnimationPriority.Movement
walk:Play(0.2, 1, 1)          -- fade seconds, weight, speed
```

`Play(fadeTime, weight, speed)` fades in; `Stop(fadeTime)` fades out;
`AdjustWeight` and `AdjustSpeed` blend while playing. `TimePosition` is
writable. `Stopped`, `DidLoop`, and `Ended` are signals.

## Clip targets

Clips drive targets by name:

- Skinned `MeshPart` joints.
- `MotorConstraint`s, driven by the clip's rotation away from its rest pose.
- Other positional Instances (Parts, Cameras), whose properties can animate.

Priorities (`Core`, `Idle`, `Movement`, `Action`, `Action2` ... `Action4`)
decide whose weight wins. Higher priorities take their weight first, so an
action can override movement and then fade back.

## Clip orientation

`Animator.ClipRotation` maps clip model space to the rig's space for motors.
Blender rigs facing `-Y` export facing `+Z`; a rig facing `-Z` wants a half turn
about Y:

```luau
animator.ClipRotation = Quaternion.fromEuler(math.pi, 0, 0)
```

## Procedural posing

A `MeshPart` can be posed directly, which is useful for aim, IK, and hand
gestures. An `Animator` driving the same joint overwrites it on its next
update, so procedural writes belong after animation or on joints no clip
drives. For a correction that must survive every Animator (foot IK, look-at),
connect to `RunService.PreRender`: it fires after the AnimationSystem and
before the frame is rendered, unlike `RunService.Heartbeat`.

```luau
mesh:SetJointPFrame("RightUpperArm", aimFrame)
mesh:SetHandCurl("RightHand", 0.8, 1)
mesh:Stain(point, 0.05, Color3.new(0.55, 0.03, 0.04), 0.8, 1)
```

`GetJointNames`, `GetJointPFrame`, `GetJointWorldPFrame`,
`GetClosestSkinVertex`, and `GetSkinVertexWorldPFrame` read the current pose.
`ResetPose` returns to bind pose. `Stain` lays a soft, irregular patch (blood,
mud, water) into the part's own stain texture, painted through its first UV
set, so it shows on whatever MeshPart it hits: skin, a garment, a prop. Wet
stains glisten, darken absorbent cloth and spread through it, then dry.
`ClearStains` wipes them; `StainResolution` (0 turns stains off) and
`StainAbsorbency` tune the texture per part.

## Reading blended results

`Animator:GetJointPFrame(target)` returns what the last animation update wrote
for a joint or Instance, or nil when nothing animates it. Blend that into your
own motor control instead of guessing the clip's contribution.

## Performance

Skinning is CPU work. Very high vertex counts and many simultaneous skinned
characters cost more than static meshes. Prefer `MeshPart` LODs or fewer
characters where possible.

## Authoring a clip

Use **Animation > Create / Edit** to author keyframes against a scene rig
without leaving the editor.

1. Select a skinned `MeshPart` and press **New Clip**. The rig is bound by
   joint name, so any scene rig with the same names can preview it.
2. Choose a joint in **Joints**. Set the playhead, then drag Translation,
   Rotation, or Scale. Dragging keys the transform at the playhead; **Key**
   keys one property and **Key pose** keys all three.
3. Move the playhead and pose again to build the clip. The strip under the
   timeline shows keys for the selected joint and can be clicked to scrub.
4. Step or Linear is chosen for new keys; per-channel interpolation can be
   changed to Step, Linear, or Cubic in the key table. Delete individual keys
   there, use **Undo/Redo** for edits, and set **Length** for the duration.
5. **Save** writes `<asset root>/animations/<name>.yorkanim` (by default
   `assets/source/animations/`) and registers an asset ID.
   `Animator:LoadAnimation("<asset id>")` loads it in the game exactly like an
   imported first clip.

The authoring workspace keys skeleton joints. Imported clips can still target
Cameras and MotorConstraints; use a DCC for those targets. Preview is Edit-mode
only and never modifies the saved scene. If the clip is open while you test,
its rig reconnects after **Stop**.

## Previewing clips

**Imported clips** plays a glTF clip on the file's own rig or any skinned
`MeshPart` in the scene whose joint names match. **Create / Edit** does the same
for authored clips while you key them. Both show the matched target count per
rig, and both are Edit-mode only: joints return to rest when stopped and the
scene is never changed. See **Tutorial: walk-ons and cutscenes** for scripted
scene playback.

## Motion databases

A `.yorkmotion` database is the retargeted motion-capture data `MotionMatcher`
searches at runtime. Build one offline (`game/projects/human/tools/build_motion_db.py`
is the reference builder), import it in Asset Manager, then open
**Animation > Motion databases**.

- Choose a scene rig whose joint names match the database to scrub and play the
  selected range. The panel shows contacts, root speed, yaw rate, joint mapping,
  and the feature layout. Preview is Edit-mode only.
- Rename a range inline, **Duplicate** it, or **Delete** it. A database always
  keeps at least one range. **Save** rewrites the `.yorkmotion` in place and
  keeps its asset ID; **Revert** reloads the file from disk.
- **Import** accepts an authored `.yorkanim` or any clip from an imported glTF.
  The clip is resampled to the database's frame rate, its root motion, contacts,
  and motion-matching features are recomputed, and feature normalization is
  refreshed across the whole database. The clip must be authored against the
  preview rig's joints, and the database must use the standard foot, hip, and
  trajectory feature layout (the layout `build_motion_db.py` writes).
)DOC"
            },
            {
                "audio", "Audio", "Engine",
                R"DOC(# Audio

York has two audio paths: `Sound` instances in the World, and
`AudioService:PlayOneShot` for fire-and-forget effects.

## Sound instances

```luau
local sound = Instance.new("Sound")
sound.SoundAsset = "a41d..."
sound.Volume = 0.8
sound.Looped = true
sound.Group = "Music"
sound.Parent = game.World
sound:Play()
```

A `Sound` under a positional Instance (a Part) is 3D: `RollOffMinDistance` and
`RollOffMaxDistance` control attenuation in metres. Anywhere else it is 2D.
`Pitch` is `0.1..8`, `Volume` is `0..10`. `Autoplay` starts it when the game
runs. `TimePosition` is writable; `TimeLength`, `Playing`, and `Paused` are
read-only. `Ended` fires when a non-looping sound finishes.

## One-shots

```luau
local audio = game:GetService("AudioService")
audio:PlayOneShot("a41d...", {
    Position = impactPoint,
    Volume = 1,
    Pitch = 1.05,
    RollOffMinDistance = 4,
    RollOffMaxDistance = 80,
    Group = "SFX",
})
```

The return value is false when the sound did not start: unknown asset, out of
earshot, or the voice limit with louder sounds already playing. `Preload`
decodes ahead of time. `SetMasterVolume` is `0..1`; groups are `0..10` and
exist once named.

## Listener and time scale

`SetListener(partOrCamera)` listens from an Instance; nil returns to the
camera. `AffectedByTimeScale` lets pitch follow
`RunService:SetTimeScale`; turn it off for music. Pause suspends audio and
stops its clock; Stop resets the VM and sound state.

## Voices and device

`SetMaxVoices(1..128)` caps simultaneous voices; the default is 48. When the
limit is reached, quieter voices are cut. `IsDeviceAvailable()` is false when
the host has no output device (headless); playback is still tracked and
`Ended` still fires.

## Format

WAV, OGG, MP3, and FLAC are supported. Files longer than about eight seconds
are streamed instead of fully decoded up front. Import audio in Asset Manager
and reference it by ID.
)DOC"
            },
            {
                "multiplayer", "Multiplayer (game.Net)", "Engine",
                R"DOC(# Multiplayer (`game.Net`)

One game, one server. The server owns the World and decides what is true; clients
see what they are sent and send back only what the rules allow. There is no
peer-to-peer: every client talks to the server only.

## Ways to run

| Command | What it is |
|---|---|
| `york run project.yorkproj` | Single player (Standalone): no sockets, but `game.Net` still works, through the same checks. |
| `york run project.yorkproj --host [port]` | You play and host (Host). |
| `york serve project.yorkproj [--port N]` | Dedicated server: no window, no player. Prints `server key: ...`. |
| `york run project.yorkproj --join host[:port] [--key HEX]` | Join a server. `--key` pins the server's identity. |
| `--name NAME` | Your player name. |

`Net.GetRole()` returns `Standalone`, `Host`, `Server` or `Client`.

## Typed packets

Declare every packet once, in code that runs on both ends (a shared module), before
the game starts. Packets are typed, bit-packed to the ranges you declare, and validated
on both ends; a wrong type, an out-of-range value, or a packet sent the wrong way is an
error at the sender and a strike at the receiver.

```lua
local Net = game.Net
local Chat = Net.Event("Chat", {
    Direction = "ClientToServer",
    Args = { text = Net.String(120) },
    MaxPerSecond = 4,
})
local Buy = Net.Function("Buy", {
    Direction = "ClientToServer",
    Args = { item = Net.Int(1, 50) },
    Returns = Net.Bool(),
})

if Net.IsServer() then
    Chat.OnServerEvent:Connect(function(player, args) print(player.Name, args.text) end)
    Buy.OnServerInvoke = function(player, args) return args.item < 10 end
else
    Chat:FireServer({ text = "hello" })
    task.spawn(function()
        local ok, why = Buy:InvokeServer({ item = 3 })   -- yields; (value) or (nil, message)
    end)
end
```

Types: `Bool`, `Int(min, max)`, `UInt(max)`, `Float(min, max, step)`, `String(maxBytes)`,
`Bytes(max)`, `Vector3`, `Quaternion`, `Color3`, `Instance(className)`, `Optional`,
`Array(type, max)`, `Struct`. An `Instance` only crosses the wire if the receiver already
has it. A client can never send a script or code: the wire carries values, never source.

## Players, kicking, and who owns what

- `Net.PlayerAdded`, `Net.PlayerRemoving`, `Net.Disconnected`, `Net.GetPlayers()`.
- `player:Kick(reason)` or `Net:Kick(player, reason)`. The player is shown the reason. A client
  that sends invalid or too many packets collects strikes and is kicked automatically.
- `Net:SetReplication(instance, "Auto" | "Always" | "Never")` chooses what is sent.
- `Net:SetViewpoint(player, position)` says where a player is for streaming. A client's own
  camera report is accepted only within the streaming radius of that position.

### Network ownership

`Net:SetNetworkOwner(part, player)` hands a part's physics to one player. They simulate it
and report only its position, orientation and velocities; the server checks every report
(it must be theirs, finite, and no faster than a real object could move) and shows the result
to everyone else. `Net:SetNetworkOwner(part, nil)` takes it back. `Net:GetNetworkOwner(part)`
and `Net:IsNetworkOwner(part)` read it. A client runs physics only for what it owns; everything
else is shown as the server reports it, smoothed about 100 ms behind.

## Strict net mode

On by default. A script may not write a property of a replicated instance it does not own:
on a client that is any script; in Standalone and Host it is any script declared
`--!context client`. The error says what to do instead: change it from a server script, or
send an event. Instances a client creates itself are always writable. Turn it off with
`"net": { "strict": false }` in the `.yorkproj` manifest (or in the built game's data). Only
property writes are checked.

## Identity and safety

Traffic is encrypted and authenticated (X25519, XChaCha20-Poly1305). A server keeps its key
in `.york-server.key` next to the project, so its public key survives restarts; give clients
`--key <the printed key>` and they refuse any other server. Keep that file private.

## Built-in interface (F9)

Every game gets an engine-owned overlay: **F9** opens the debug panel (output, warnings,
errors, network). Kick and error notices appear as modals/toasts. Games can switch off the
optional ones with `game.ShellService:SetEnabled(Enum.ShellUi.KickNotice, false)`; the debug panel
cannot be disabled. See `Enum.ShellUi` for the full list.

## Loading screens

The window opens at once and the engine loads behind it. A default loading screen (progress bar
and stage text) shows while it boots. To draw your own, switch it off from the entry script and
build your UI from `game.Loading` and `game.Assets`:

```luau
game.ShellService:SetEnabled(Enum.ShellUi.LoadingScreen, false)
local gui = Instance.new("ScreenGui")
gui.ResetOnLoad = false          -- survives scene changes
gui.Parent = game.World
-- game.Loading:GetProgress(), :GetStage(), :IsReady(), .Ready
-- game.Loading:GetDetails() -> assets by count and by bytes, and what is loading now:
--   { Stage, Progress, Loaded, Total, BytesLoaded, BytesTotal,
--     Current = { { Name, Kind, Step, Progress, Bytes } }, ... }
-- game.Loading:IsSceneLoading(), :GetSceneProgress(), .SceneLoaded
-- game.Assets:Load(id) -> handle (:GetProgress(), :Wait()), :GetMemory(), :SetBudget()
```

Assets whose IDs your scripts and scenes write out are loaded ahead when the game starts. To load
one only when it is wanted (a large map, say), write its ID in two parts, `"1ea406fd-92df-" ..
"458d-856b-b300b607c1e9"`, and pass it to `game.Assets:Load`.

With the default screen off, boot does not wait for every asset: they stream in behind your UI.
`LoadScene` starts the scene's assets first and swaps once they have arrived, so the old scene
and your loading UI keep running meanwhile.
)DOC"
            },
            {
                "ui", "In-game UI", "Engine",
                R"DOC(# In-game UI

2D UI lives in `ScreenGui`s anywhere under `game.World`. Sizes and positions
are `UDim2`: a fraction of the parent plus pixels.

```luau
local gui = Instance.new("ScreenGui")
gui.Name = "Hud"
gui.Parent = game.World

local panel = Instance.new("Frame")
panel.Size = UDim2.fromScale(0.3, 0.2)
panel.Position = UDim2.new(0.35, 0, 0.4, 0)
panel.BackgroundColor3 = Color3.new(0.08, 0.09, 0.11)
panel.BackgroundTransparency = 0.15
panel.Parent = gui

local title = Instance.new("TextLabel")
title.Size = UDim2.fromScale(1, 0.4)
title.BackgroundTransparency = 1
title.Text = "York"
title.TextSize = 28
title.TextColor3 = Color3.new(0.9, 0.9, 0.86)
title.Parent = panel

local button = Instance.new("TextButton")
button.Size = UDim2.new(0, 160, 0, 40)
button.Position = UDim2.new(0.5, -80, 0.65, 0)
button.Text = "Start"
button.Parent = panel

button.Activated:Connect(function()
    print("started")
end)
```

## Layout

`GuiObject` has `Position`, `Size`, `AnchorPoint`, `Visible`, `ZIndex`,
`LayoutOrder`, `ClipsDescendants`, `Active`, `Interactable`, `AutomaticSize`,
`BackgroundColor3`, `BackgroundTransparency`, `Opacity`, and `ClassNames`.
`AbsolutePosition` and `AbsoluteSize` are filled by the layout pass after the
frame's `Heartbeat`, so they trail a property change by one frame.

`AnchorPoint` is `0..1` of the object's own size that `Position` refers to.
`UDim2.new(xScale, xOffset, yScale, yOffset)` mixes both units.
`UDim2.fromScale` and `UDim2.fromOffset` are conveniences.

Layouts and decorations:

| Class | Purpose |
|---|---|
| `UIListLayout` | stack children along one axis |
| `UIGridLayout` | grid cells |
| `UIPadding` | inset the parent's content |
| `UICorner` | rounded corners |
| `UIStroke` | border |
| `UISizeConstraint` | min/max size |
| `UIAspectRatioConstraint` | preserve an aspect ratio |

## Text and images

`TextLabel`, `TextButton`, and `TextBox` share `Text`, `TextColor3`,
`TextTransparency`, `TextSize`, `Font`, `TextWrapped`, `TextScaled`, and
alignment. `TextBox` adds `PlaceholderText`, `ClearTextOnFocus`, `Focused`, and
`FocusLost` (true when Enter submitted). `ImageLabel` and `ImageButton` add
`Image`, `ImageColor3`, `ImageTransparency`, and `ScaleType`.

`ScrollingFrame` has `CanvasSize`, `CanvasPosition`, `ScrollingEnabled`, and
`ScrollBarThickness`; `AbsoluteCanvasSize` is read-only.

## Events

`GuiObject` signals include `Activated`, `MouseButton1Click`,
`MouseButton2Click`, `MouseEnter`, `MouseLeave`, `MouseMoved`, mouse down/up,
and pointer signals that deliver UI pixel coordinates.

`UiService` reports `GetSurfaceSize()` (the window or editor viewport, in UI
pixels), `IsPointerOverUi()`, and `IsTextBoxFocused()`. While the pointer is
over active UI, game clicks are held back.

## Editor authoring

Insert a ScreenGui and child objects from the Explorer, edit their basic
properties in Properties, and see the overlay in the viewport. For richer
layouts and behaviour, build the UI from Luau; the runtime is the source of
truth. Imported fonts are selectable in the Font property and are packed into
games.
)DOC"
            },
            {
                "landscape", "Terrain, foliage, fluids, and effects", "Engine",
                R"DOC(# Terrain, foliage, fluids, and effects

## Terrain

`Terrain` is a square procedural heightfield centred on the World origin.
`Size` is metres across; `Resolution` is samples per side (`65..2049`);
`Height` is the vertical range; `HillScale` is the width of a typical hill;
`Seed` varies the shape; `FlatRadius` keeps the middle nearly flat.

```luau
local terrain = Instance.new("Terrain")
terrain.Size = 256
terrain.Resolution = 513
terrain.Height = 30
terrain.HillScale = 48
terrain.Seed = 7
terrain.FlatRadius = 12
terrain.Parent = game.World

local height = terrain:GetHeight(10, -4)
local normal = terrain:GetNormal(10, -4)
```

Select a Terrain, enable **Sculpt terrain** in World Tools, and drag in the
viewport to raise or lower it. Radius and strength control the brush; Shift
inverts. Strokes are undoable and saved with the scene. Clear sculpt edits
before changing resolution.

## Forest

A `Forest` scatters trees over its parent Terrain from a model whose nodes are
named `<variant>_LOD<n>`. Distance picks the LOD; billboards cover the far
range.

```luau
local forest = Instance.new("Forest")
forest.TreeAsset = "6f0c0f4e-..."   -- model with Pine_LOD0, Pine_LOD1, ...
forest.Count = 400
forest.Seed = 12
forest.MinScale = 0.8
forest.MaxScale = 1.4
forest.MaxSlope = 35
forest.ClearRadius = 8
forest.Lod1Distance = 60
forest.Lod2Distance = 140
forest.BillboardDistance = 300
forest.DrawDistance = 600
forest.WindSway = 0.02
forest.LeafFlutter = 0.05
forest.Parent = terrain
```

`GetTreesNear(position, radius)` returns trunk positions and radii for
collision. `PlaceTree(position, scale, yaw, variant)` adds a hand-placed tree;
`Count = 0` leaves only placed trees. `ClearPlacedTrees` removes them.

## Grass

`Grass` draws procedural blades around the camera over its parent Terrain.

```luau
local grass = Instance.new("Grass")
grass.Density = 24          -- clumps per square metre near the camera
grass.Radius = 60
grass.Flowers = 0.2
grass.BladeHeight = 0.35
grass.Color = Color3.new(0.22, 0.35, 0.12)
grass.WindSway = 0.1
grass.Parent = terrain
```

`Interact(position, radius, pressure, blood)` bends blades transiently;
callers replace interactions each frame. `Stain(position, radius, amount)`
leaves blood that persists until `ClearStains`.

## Fluid

A `Fluid` is a body of liquid. Every Fluid in the World is simulated together
on the GPU (MLS-MPM at 7.5 mm particles) against the parts, MeshParts and
Terrain near it, and drawn as one liquid surface. A `FluidMaterial` says what
it is: set its `Preset` (`Water`, `Blood`, `Honey`, `Gelatin`, `Oil`, `Mud`)
or its physical properties in real units.

```luau
local blood = Instance.new("Fluid")
local material = Instance.new("FluidMaterial")
material.Preset = "Blood"
material.Parent = blood
blood.ShutterTime = 0.02
blood.Parent = game.World

-- An arterial spurt: a jet 3 mm across for a fifth of a second.
blood:EmitStream(wound, direction * 3, 0.003, 4e-6, 0.2)
-- Spatter: 2 ml thrown within 0.4 rad of the direction.
blood:Emit(wound, direction * 4, 2e-6, 0.4)
-- Mist: 0.3 ml of droplets 0.3-1.5 mm across, a wide cone.
blood:EmitSpray(wound, direction * 6, 3e-7, 0.6, 0.0003, 0.0015)

blood.Impacted:Connect(function(position, normal, speed, volume, hit)
    print(position, speed, volume, hit)
end)
```

`EmitBox(frame, size, velocity)` fills a box at rest density (a block of
gelatin). `EmitSpray(origin, velocity, volume, spread, minDiameter,
maxDiameter)` throws droplets finer than the liquid's particles (0.3-3 mm by
default): they fly with air drag, streak with `ShutterTime`, merge when they
meet, join the liquid they fall into and fire `Impacted` and stain where they
strike a surface. With `SprayBreakup` on (the default), fast drops of the
liquid that fly off on their own break up into spray of the same volume.
`GetSprayCount()` counts droplets in flight. `Clear()` removes it all; `GetParticleCount()` is one to two frames
late. Liquid that settles thinner than a particle on the ground (or what
its spray leaves there) becomes part of a surface layer round the camera: a
smooth pool or film that runs downhill, merges, spills over edges back into
the liquid, soaks into porous ground and evaporates. On walls it runs down in
streaks. With `Stains` on, MeshParts it strikes (with a `StainResolution`) are
stained in its colour, and its pools and streaks dry to a residue that tints
grass; off, they only evaporate.
At most 15 Fluids hold liquid at once. Without a GPU, emits are accepted and
nothing is simulated.

## Vignette and camera effects

`Vignette` tints, blurs, and softens the screen edge. `Intensity` is the tint
amount, `Color` the tint, `Radius` where it starts (`0` centre, `1` corners),
`Softness` how far past the radius it takes to reach full, and `Blur` the edge
blur.

```luau
local hurt = Instance.new("Vignette")
hurt.Color = Color3.new(0.6, 0, 0)
hurt.Intensity = 0.5
hurt.Radius = 0.45
hurt.Softness = 0.6
hurt.Blur = 0.2
hurt.Parent = game.World
```

Post effects (bloom, exposure, sun rays, depth of field, ambient occlusion,
motion blur) live anywhere in the World; the first enabled instance of each
class applies. See **Rendering** for the table.
)DOC"
            },
            {
                "building", "Building and shipping", "Engine",
                R"DOC(# Building and shipping

## In the editor

**Build...** (Ctrl/Cmd+B) asks for a folder and stages a standalone Release
game there. The result is the `york-player` runtime plus the project content it
needs; it does not require the editor or the source tree.

What ships:

- the Release player executable (built by a nested configure if the editor is
  not a Release build),
- `src/` Luau compiled into the pack,
- referenced assets, cooked where the player does not need the source,
- scenes, including the startup scene,
- shaders.

Save before building. Build reads saved files, not unsaved buffers.

## Startup order

A built game resolves its project, loads the startup scene if one is set, then
runs `main.luau`. A project with no scene starts with an empty World and lets
the entry script build it. Scene loading is replace-style; engine-owned objects
survive.

## The player

`york-player` is the runtime a game ships with. It loads a game pack, creates
the Engine, loads the startup scene, and runs the entry bytecode. It does not
read project source files or compile Luau at runtime.

## Play, Run, and Build

- **Play** uses the open scene and the current buffers' saved state; Stop
  restores the pre-play snapshot.
- **Run** simulates physics without scripts and keeps the edit camera.
- **Build** produces a Release package; debug-only editor state is never part
  of it.

## The `york` CLI

The CLI shares the editor core, so it packs through the same builder:

```text
york new MyGame
york validate MyGame/MyGame.yorkproj
york run MyGame/MyGame.yorkproj
york build MyGame/MyGame.yorkproj dist
```

Exact flags are shown by `york --help`. The CLI never opens a window.

## Asset identity in builds

Game packs resolve stable asset IDs. Moving a source in the project and
reimporting preserves the ID; scenes and scripts keep working. A missing or
duplicate ID is an error, not a silent substitution.

## What is not packaged yet

Native installers, platform signing, and store packaging are outside the
editor's Build. The output is a runnable folder you can launch and distribute
yourself.
)DOC"
            },
            {
                "first-project", "Tutorial: your first project", "Tutorials",
                R"DOC(# Tutorial: your first project

This walks from an empty folder to a moving part in Play and a built game.

## 1. Create the project

**File > New Project**, name it `HelloYork`, choose a location, and Create.
The editor writes:

```text
HelloYork/
  HelloYork.yorkproj
  src/main.luau
  scenes/
  assets/source/
```

`main.luau` is the entry script. The project has no scene, which is valid.

## 2. Make something move

Open `src/main.luau` from the Explorer's Scripts service or Asset Manager and
replace it with:

```luau
local part = Instance.new("Part")
part.Name = "Hello"
part.Size = Vector3.new(4, 1, 4)
part.Position = Vector3.new(0, 0.5, 0)
part.Color = Color3.new(0.35, 0.6, 0.9)
part.Parent = game.World

local run = game:GetService("RunService")
local elapsed = 0

run.Heartbeat:Connect(function(deltaSeconds: number)
    elapsed += deltaSeconds
    part.Position = Vector3.new(0, 0.5 + math.sin(elapsed * 2) * 0.5, 0)
end)
```

## 3. Play

Press **F5**. The viewport runs the script and the part bobs. Press
**Shift+F5** to Stop. The World returns to its pre-play state, and the script
VM is discarded; the next Play starts fresh.

If the part is not visible, the edit camera may be looking elsewhere. Select
the World in Explorer, press **F** in the viewport to frame the selection, or
use the viewport's orbit/pan controls.

## 4. Add an authored scene

- **File > New Scene**.
- Drag a Part from the ribbon or right-click the World in Explorer and insert
  one.
- Move it with the Move tool (**2**).
- **Ctrl/Cmd+S**, name it `Main`.
- **File > Use as Startup Scene**.

Now Play loads `scenes/Main.yorkscene` first, then runs `main.luau`. The script
still creates its own part; the scene is the authored baseline.

## 5. Build

**Ctrl/Cmd+B**, choose an empty folder, and Build. Launch the produced
`york-player` (or the app bundle on macOS). It runs the same scene and script
without the editor.

## Where next

- **Tutorial: a first scene** for transforms and Models.
- **Tutorial: character controller** for input and physics.
- **Scripting runtime** for require, contexts, and services.
)DOC"
            },
            {
                "first-scene", "Tutorial: a first scene", "Tutorials",
                R"DOC(# Tutorial: a first scene

Scenes are authored content saved as `.yorkscene`. They are optional, but they
are the fastest way to build a baseline that scripts can extend.

## Create and save

1. **File > New Scene**.
2. The Explorer shows the World. Right-click it and **Insert Object > Part**.
3. Select the part. In Properties set `Size` to `(8, 1, 8)`, `Position` to
   `(0, -0.5, 0)`, and name it `Floor`.
4. Insert another Part, name it `Crate`, size `(1, 1, 1)`, position
   `(0, 0.5, 0)`.
5. **Ctrl/Cmd+S**, name the scene `Arena`.
6. **File > Use as Startup Scene**.

## Transform with the gizmo

- **2** Move, **3** Rotate, **4** Scale, **1** Select.
- Drag an axis for one dimension; drag the centre for free movement.
- Snap increments are in the ribbon (metres and degrees).
- **Ctrl/Cmd+L** switches local axes, so rotating a tilted part feels natural.
- **Ctrl/Cmd+D** duplicates the selection in place; drag it away.

## Group into a Model

Select the crates you want to move together and press **Ctrl/Cmd+G**. The
selection becomes a `Model`. Its pivot is the `PrimaryPart` if you set one,
otherwise the centre of the first parts added. `Model:PivotTo(frame)` moves the
whole group; children keep their local frames.

## Parent and inspect

Drag in the Explorer to reparent. The Properties panel shows reflected
properties grouped by category; a live simulation property is marked as not
serialized. Edits are undoable with **Ctrl/Cmd+Z**.

## Play the scene

Press **F5**. The scene loads, `main.luau` runs, and physics starts. Stop
restores the authored snapshot. In Play you can still select Instances and
edit them; those edits are part of the test session and are discarded by Stop.

## Scenes from Luau

```luau
-- Replace the World with scenes/Arena.yorkscene at the end of the frame.
game.SceneService:LoadScene("Arena")
```

The name is the file stem in `scenes/`. The request errors immediately for an
invalid name or missing file; a malformed scene reports an error and leaves the
current World intact. Engine-owned objects survive, and the script VM keeps
running.

## Save discipline

Scenes and scripts are separate files. **Ctrl/Cmd+Shift+S** saves the scene and
every open script. Autosave writes recovery copies under `.york/recovery/` and
never replaces your files; recovery is offered on the next open.
)DOC"
            },
            {
                "character-controller", "Tutorial: character controller", "Tutorials",
                R"DOC(# Tutorial: character controller

This builds a capsule character with input actions, gravity, a ground check,
jumping, and a follow camera. It uses only the public Luau API.

## 1. Register actions

```luau
local input = game:GetService("InputService")
local run = game:GetService("RunService")

input:RegisterAction("Move", {
    Direction = {
        Up = Enum.KeyCode.W,
        Down = Enum.KeyCode.S,
        Left = Enum.KeyCode.A,
        Right = Enum.KeyCode.D,
    },
})
input:RegisterAction("Jump", Enum.KeyCode.Space)
```

`GetActionDirection("Move")` returns a `Vector3` whose X is right-minus-left
and Y is forward-minus-back. The Z component is zero.

## 2. Build the body

```luau
local body = Instance.new("Part")
body.Name = "Player"
body.Shape = "Capsule"
body.Size = Vector3.new(0.8, 1.2, 0.8)
body.Position = Vector3.new(0, 2, 0)
body.BodyMode = "Dynamic"
body.CanCollide = true
body.Friction = 0.6
body:SetDamping(0.2, 0.5)
body.Parent = game.World
```

A capsule runs along local Y. Its `Size` is `(diameter, segment length,
diameter)`; the round caps extend beyond the segment, so this character is a
little over 2 m tall.

## 3. Move in PreSimulation

```luau
local speed = 6
local jumpSpeed = 6
local grounded = false

run.PreSimulation:Connect(function()
    local direction = input:GetActionDirection("Move")
    local velocity = body.Velocity
    body.Velocity = Vector3.new(
        direction.X * speed,
        velocity.Y,
        -direction.Y * speed
    )

    local ground = game.World:Raycast(
        body.Position,
        Vector3.new(0, -1, 0),
        1.4,
        body
    )
    grounded = ground ~= nil

    if grounded and input:WasActionPressed("Jump") then
        body.Velocity = Vector3.new(body.Velocity.X, jumpSpeed, body.Velocity.Z)
    end
end)
```

`PreSimulation` runs once per fixed tick, so forces and velocities are applied
at the solver's cadence. Do not put camera smoothing or UI here; use
`Heartbeat`.

## 4. Follow with the camera

```luau
run.Heartbeat:Connect(function()
    local camera = game.Camera
    if camera == nil then
        return
    end
    local eye = body.Position + Vector3.new(0, 3, 8)
    local look = body.Position - eye
    camera.PFrame = PFrame.new(
        eye,
        Quaternion.lookAt(look, Vector3.new(0, 1, 0))
    )
end)
```

`Quaternion.lookAt(forward, up)` builds the rotation; `PFrame.new` combines it
with the eye position. Set the frame, not `Position` and rotation separately,
to avoid a one-frame mismatch.

## 5. Make the floor

```luau
local floor = Instance.new("Part")
floor.Name = "Floor"
floor.Size = Vector3.new(60, 1, 60)
floor.Position = Vector3.new(0, -0.5, 0)
floor.Friction = 0.8
floor.Parent = game.World
```

Play. The capsule falls, lands, moves with WASD, and jumps when grounded.

## 6. Tune and extend

- Use `SetDamping` for air control; lower angular damping lets the capsule roll.
- Replace the raycast with a shape cast or several rays for ledges.
- For a third-person orbit, drive a yaw/pitch pair from `GetMouseDelta` and
  `SetMouseBehavior(Enum.MouseBehavior.LockCurrentPosition)` while the button
  is held.
- Add an `Animator` and a rig for animation; see **Animation**.
- Keep the controller's own parts in one non-zero `CollisionGroup` if you add
  limbs so they do not fight each other.

## Common pitfalls

- Moving a dynamic body by writing `Position` every frame teleports it and
  destroys velocity; write `Velocity` in `PreSimulation`.
- `WasActionPressed` is an edge, not a level; call it once per frame or tick.
- A raycast that starts inside the floor can miss; start above the feet and
  use a sensible distance.
)DOC"
            },
            {
                "physics-tutorial", "Tutorial: physics joints", "Tutorials",
                R"DOC(# Tutorial: physics joints

This builds a small mannequin from parts and constraints, then gives it a push.
It mirrors the `physics_playground` sample project.

## Parts and attachments

```luau
local function part(name: string, size: Vector3, position: Vector3, dynamic: boolean): Part
    local result = Instance.new("Part")
    result.Name = name
    result.Size = size
    result.Position = position
    if dynamic then
        result.BodyMode = "Dynamic"
        result:SetDamping(0.15, 0.25)
    end
    result.Parent = game.World
    return result
end

local function attachment(parent: Instance, offset: Vector3): Attachment
    local result = Instance.new("Attachment")
    result.Position = offset
    result.Parent = parent
    return result
end
```

The helper returns typed values so the editor's analysis can follow the code.

## Build the figure

```luau
local floor = part("Floor", Vector3.new(20, 1, 20), Vector3.new(0, -0.5, 0), false)
local torso = part("Torso", Vector3.new(1, 1.5, 0.5), Vector3.new(0, 3, 0), true)
local head = part("Head", Vector3.new(0.7, 0.7, 0.7), Vector3.new(0, 4.1, 0), true)
local arm = part("Arm", Vector3.new(0.35, 1.2, 0.35), Vector3.new(0.75, 3.15, 0), true)
local leg = part("Leg", Vector3.new(0.4, 1.2, 0.4), Vector3.new(0, 1.65, 0), true)
```

## Joints

```luau
local neck = Instance.new("BallSocketConstraint")
neck.Name = "Neck"
neck.AttachmentA = attachment(torso, Vector3.new(0, 0.75, 0))
neck.AttachmentB = attachment(head, Vector3.new(0, -0.35, 0))
neck:SetLimits(true, 0.7, -0.4, 0.4)
neck.Parent = game.World

local shoulder = Instance.new("MotorConstraint")
shoulder.Name = "Shoulder"
shoulder.AttachmentA = attachment(torso, Vector3.new(0.575, 0.5, 0))
shoulder.AttachmentB = attachment(arm, Vector3.new(-0.175, 0.35, 0))
shoulder:SetLimits(35, 15)
shoulder:SetResponse(30, 8)
shoulder:SetTarget(PFrame.new(Vector3.new(0, 0, 0), Quaternion.new(0.98, 0, 0, 0.2)))
shoulder.Parent = game.World

local hip = Instance.new("HingeConstraint")
hip.Name = "Hip"
hip.AttachmentA = attachment(torso, Vector3.new(0, -0.75, 0))
hip.AttachmentB = attachment(leg, Vector3.new(0, 0.6, 0))
hip:SetLimits(true, -0.8, 0.8)
hip.Parent = game.World
```

Attachments are positional: their `Position` is local to the part they are
parented to. The two attachment frames should coincide at the joint's rest
pose.

## Push it

```luau
torso:ApplyImpulse(Vector3.new(0.5, 0, 0))
```

Play. The figure falls, the joints hold, and the impulse topples it. The neck
swings within its limits; the shoulder motor tries to hold its target.

## Collision groups

If the limbs overlap at rest, give them one non-zero group:

```luau
for _, part in { torso, head, arm, leg } do
    part.CollisionGroup = 12
end
```

Parts in the same non-zero group never collide with one another, but still
collide with the floor and other groups.

## Break it

```luau
shoulder:SetBreakThresholds(200, 80)
shoulder.Broken:Connect(function()
    print("shoulder broke")
end)
```

A constraint breaks when the force or torque exceeds its threshold. `Broken`
fires once; the constraint stops solving.

## Read the result

```luau
run.Heartbeat:Connect(function()
    for _, contact in game.World:GetContacts(1) do
        -- contact.A, contact.B, contact.Position, contact.Normal, contact.Impulse
    end
end)
```

Contacts are from the last fixed tick, with the normal impulse summed over
substeps and contact points. Use them for impact sounds, dust, or damage
without another raycast.
)DOC"
            },
            {
                "animation-tutorial", "Tutorial: play an animation", "Tutorials",
                R"DOC(# Tutorial: play an animation

## 1. Import a rigged model

Import a rigged glTF with a walk clip in Asset Manager. The model must have a
skeleton and at least one animation. Select it and note the asset ID. If the
file has several clips, they are named; the first is the bare ID, the rest are
`"<id>#<name>"` or `"<id>#<index>"`.

## 2. Place the mesh

Insert the model into the scene from Asset Manager (drag it into the
viewport, or **Place in Scene**). The mesh becomes a `MeshPart` with its
skeleton. Add an `Animator` under it:

```luau
local mesh = game.World:FindFirstChild("Character") :: MeshPart
local animator = Instance.new("Animator")
animator.Parent = mesh
```

Name the placed MeshPart `Character`, or change the lookup. You can also create
the MeshPart from Luau and assign `MeshAsset`.

## 3. Load and play

```luau
local walk = animator:LoadAnimation("6f0c0f4e-...#Walk")
walk.Looped = true
walk.Priority = Enum.AnimationPriority.Movement
walk:Play(0.25, 1, 1)
```

`Play(fadeTime, weight, speed)` fades in over 0.25 s at full weight and normal
speed. `Stop(0.2)` fades out. `AdjustWeight` and `AdjustSpeed` change a playing
track without restarting it.

## 4. Blend an action

```luau
local punch = animator:LoadAnimation("6f0c0f4e-...#Punch")
punch.Looped = false
punch.Priority = Enum.AnimationPriority.Action
punch:Play(0.08, 1, 1)

punch.Ended:Connect(function()
    print("punch finished")
end)
```

Higher priorities take their weight first. The walk keeps playing underneath
and comes back as the punch fades.

## 5. Fix the clip orientation

If the character faces the wrong way, the clip's model space differs from the
rig's. Blender rigs facing `-Y` export facing `+Z`; a rig facing `-Z` wants a
half turn about Y:

```luau
animator.ClipRotation = Quaternion.fromEuler(math.pi, 0, 0)
```

## 6. Pose procedurally

Aim an arm or close a hand without a clip:

```luau
local frame = mesh:GetJointPFrame("RightUpperArm")
local target = PFrame.new(frame.Position, Quaternion.lookAt(aimDirection, Vector3.new(0, 1, 0)))
mesh:SetJointPFrame("RightUpperArm", target)
mesh:SetHandCurl("RightHand", 0.9, 1)
```

`SetJointPFrame` takes a frame local to the joint's parent. Use
`GetJointPFrame` to read the current local frame and `GetJointWorldPFrame` to
read the world frame. An Animator driving the same joint writes over the
procedural pose on its next update.

## 7. Inspect the rig

```luau
for _, joint in mesh:GetJointNames() do
    print(joint, mesh:GetJointWorldPFrame(joint).Position)
end
```

`GetClosestSkinVertex` and `GetSkinVertexWorldPFrame` map a world point to a
stable vertex and back; useful for hit effects and blood. `Stain` lays blood
on the part, and it follows the skeleton until `ClearStains`.
`SetWounds` lays pictures instead (bruises, cuts, bullet holes): cells of a
sheet of two images, each placed round a skin vertex on the resting shape, so
they never slide or dry.

## Troubleshooting

- No joints: the glTF has no skin, or the mesh was imported as static.
- `LoadAnimation` fails: the asset ID is wrong, the file has no clip, or the
  clip name after `#` does not exist.
- Nothing moves: the Animator must be under the MeshPart, and the clip must
  target joints or motors that exist by name.
)DOC"
            },
            {
                "animation-scenes", "Tutorial: walk-ons and cutscenes", "Tutorials",
                R"DOC(# Tutorial: walk-ons and cutscenes

Two common scripted scenes: an actor crossing the set with no special camera,
and a cutscene that moves a Camera as well. Both start by checking clips and
rigs in the **Animation** panel.

## Which rigs support a clip

Open **Animation** (Window > Animation) and pick the imported model under
**Imported clips**. Each clip lists the scene's skinned `MeshPart`s with a
`matched/total joints` count. A rig supports the clip when its skeleton has
joints with the clip's target names. Click **Preview** to pose that MeshPart in
the viewport, then use **Play** or scrub the timeline. This preview is Edit-mode
only: it is never saved, and Play/Run use the game's own Animators. For a walk
cycle that is not in a DCC, build it under **Create / Edit** as described in the
**Animation** guide, then use the same asset ID here.

## Walk-in with no camera

Place a rigged `MeshPart` named `Player` in the scene. You do not create a
Camera: the engine's observer camera keeps rendering, and the walk is a looped
clip plus scripted movement. Add an `Animator` under the MeshPart in the scene,
or create it in `main.luau`:

```luau
local RunService = game:GetService("RunService")
local player = game.World:FindFirstChild("Player") :: MeshPart
assert(player ~= nil, "Place the rigged Player MeshPart in the scene")

local animator = player:FindFirstChild("Animator") :: Animator?
if animator == nil then
    animator = Instance.new("Animator")
    animator.Parent = player
end

local walk = animator:LoadAnimation("<asset-id>#Walk")
walk.Looped = true
walk.Priority = Enum.AnimationPriority.Movement
walk:Play(0.2)

local finish = player.Position + Vector3.new(12, 0, 0)
local speed = 1.8 -- Tune to the clip's stride, in m/s

RunService.Heartbeat:Connect(function(dt)
    local offset = finish - player.Position
    local distance = offset.Magnitude
    if distance <= 0.01 then
        walk:Stop(0.3)
        return
    end
    local direction = offset.Unit
    player.Position = player.Position + direction * math.min(speed * dt, distance)
    -- This rig faces +Z in its file. A -Z rig needs a half turn about Y.
    player.PFrame = PFrame.new(
        player.Position,
        Quaternion.fromAxisAngle(Vector3.new(0, 1, 0), math.atan2(direction.x, direction.z))
    )
end)
```

The clip poses joints; it does not translate the MeshPart. Crossing the scene
is that `Heartbeat` movement. If the clip contains root motion in the hips,
either leave the hips alone and drive the whole MeshPart, or ignore the root
motion and move at a matching speed. Match `speed` to the clip's stride so the
feet do not slide.

A one-shot walk-in is the same with `walk.Looped = false`, then
`task.wait(walk.Length)` before the next line. The observer camera is enough; a
Camera instance is only needed when you want a specific shot.

## Cutscene with a camera

Build a `Model` named `Intro` containing the actor MeshPart(s) and a `Camera`
named after the clip's camera target (here `Shot`). Put one `Animator` under
`Intro`. Clip targets are matched by name, so:

- channels that target joints pose the skinned MeshParts;
- channels that target `Shot` set its `PFrame`.

In Blender, name the camera object `Shot` and export the camera animation with
the body clip. glTF animation has translation and rotation paths but no FOV
path, so the import keeps camera position and orientation; set
`shot.FieldOfView` in code if the lens must change between shots.

```luau
local world = game.World
local intro = world:FindFirstChild("Intro") :: Model
assert(intro ~= nil, "Name the cutscene Model Intro")
local shot = intro:FindFirstChild("Shot") :: Camera
assert(shot ~= nil, "Name the cutscene Camera Shot")
local observer = world:FindFirstChild("Observer") :: Observer

local previousCamera = observer.CurrentCamera
local animator = Instance.new("Animator")
animator.Parent = intro

local dolly = animator:LoadAnimation("<asset-id>#Dolly")
dolly.Looped = false
dolly.Priority = Enum.AnimationPriority.Action4
dolly:Play(0)

local action = animator:LoadAnimation("<asset-id>#WalkIn")
action.Looped = false
action:Play(0)

observer.CurrentCamera = shot

dolly.Stopped:Connect(function()
    observer.CurrentCamera = previousCamera
    animator:StopAll(0.25)
    -- Optional for a one-shot: intro:Destroy()
end)
```

`Stopped` fires at the end of a non-looped clip. The callback returns Play to
the camera that was current before the shot. As the track fades out, the
Animator returns `Shot` to the frame it had before the clip.

Several shots in a row are several Camera instances and several one-shot
tracks. Switch `observer.CurrentCamera` at each `Stopped`, or start each track
with `track.TimePosition` and wait with `task.wait`.

Do not nest another `Animator` under an actor inside `Intro`: an Animator skips
a subtree that has its own Animator. Use one Animator for the cutscene Model,
or give each actor its own and animate the camera from a separate Animator
whose rig contains only the Camera.

## Checking a cutscene in the editor

The Animation panel previews a clip on a scene rig by name; it does not move
the editor camera. To check a camera clip, run the cutscene with **F5** and
watch the game camera, or scrub the clip in the Animation panel and inspect its
targets. Camera and motor targets are authored in a DCC; after **Reimport** in
Asset Manager the asset ID stays the same. Body and prop joints can be edited
under **Create / Edit** without rebuilding the asset.
)DOC"
            },
            {
                "audio-tutorial", "Tutorial: sound", "Tutorials",
                R"DOC(# Tutorial: sound

## 1. Import audio

Import a `.wav`, `.ogg`, `.mp3`, or `.flac` in Asset Manager. Select it and
note the asset ID. The preview button plays it without starting the game.

## 2. A looping 3D sound

```luau
local speaker = Instance.new("Part")
speaker.Size = Vector3.new(0.5, 0.5, 0.5)
speaker.Position = Vector3.new(4, 2, 0)
speaker.Parent = game.World

local sound = Instance.new("Sound")
sound.SoundAsset = "a41d..."
sound.Looped = true
sound.Volume = 0.7
sound.Group = "Music"
sound.RollOffMinDistance = 4
sound.RollOffMaxDistance = 60
sound.Parent = speaker
sound:Play()
```

Because the Sound is under a positional Part, it is 3D: full volume inside 4 m,
silent past 60 m. Parented to the World or a non-positional object, it is 2D.

## 3. One-shot effects

```luau
local audio = game:GetService("AudioService")

local function playImpact(point: Vector3, strength: number)
    audio:PlayOneShot("a41d...", {
        Position = point,
        Volume = math.clamp(strength, 0.1, 1),
        Pitch = 0.9 + math.random() * 0.2,
        RollOffMinDistance = 4,
        RollOffMaxDistance = 80,
        Group = "SFX",
    })
end
```

`PlayOneShot` returns false if it did not start (unknown asset, out of earshot,
or the voice limit). It never blocks on I/O after the first play.

## 4. Mix groups

```luau
audio:SetGroupVolume("Music", 0.4)
audio:SetGroupVolume("SFX", 0.9)
audio:SetMasterVolume(0.8)
```

Groups are created by naming them. Master volume is `0..1`; group volume is
`0..10`. `SetMaxVoices(1..128)` caps simultaneous voices; the default is 48.

## 5. Listener and time scale

By default the listener follows the game camera. To listen from a character:

```luau
audio:SetListener(character)
-- later
audio:SetListener(nil)
```

`AffectedByTimeScale` lets pitch follow `RunService:SetTimeScale`; turn it off
for music. `TimePosition` is writable; `TimeLength`, `Playing`, and `Paused`
are read-only. `Ended` fires for non-looping sounds.

## 6. Pause and stop

Pause freezes the simulation and suspends audio. Stop resets the VM; Sound
instances in the scene return to their authored state on the next Play. The
audio service tracks playback even when the host has no output device;
`IsDeviceAvailable()` tells you which case you are in.

## Troubleshooting

- No sound: check the asset ID, the group volume, and the listener distance.
- A one-shot returns false: it may be out of earshot or cut by the voice limit.
- Music changes pitch with slow motion: set `AffectedByTimeScale = false`.
)DOC"
            },
            {
                "ui-tutorial", "Tutorial: a HUD", "Tutorials",
                R"DOC(# Tutorial: a HUD

This builds a small screen-space HUD with a panel, a label, and a button.

## 1. ScreenGui

```luau
local gui = Instance.new("ScreenGui")
gui.Name = "Hud"
gui.DisplayOrder = 10
gui.Parent = game.World
```

`DisplayOrder` decides which ScreenGui draws on top. `Enabled = false` hides
one without destroying it.

## 2. Panel and label

```luau
local panel = Instance.new("Frame")
panel.Size = UDim2.fromScale(0.28, 0.18)
panel.Position = UDim2.new(0.02, 0, 0.02, 0)
panel.BackgroundColor3 = Color3.new(0.07, 0.08, 0.1)
panel.BackgroundTransparency = 0.15
panel.Parent = gui

local corner = Instance.new("UICorner")
corner.CornerRadius = UDim.new(0, 8)
corner.Parent = panel

local label = Instance.new("TextLabel")
label.Size = UDim2.new(1, -24, 0, 28)
label.Position = UDim2.new(0, 12, 0, 10)
label.BackgroundTransparency = 1
label.Text = "Score: 0"
label.TextSize = 22
label.TextXAlignment = "Left"
label.TextColor3 = Color3.new(0.9, 0.9, 0.86)
label.Parent = panel
```

Sizes are fractions of the parent plus pixels. `UDim2.new(1, -24, 0, 28)` is
"full width minus 24 px, 28 px tall".

## 3. Button

```luau
local button = Instance.new("TextButton")
button.Size = UDim2.new(0, 120, 0, 34)
button.Position = UDim2.new(0.5, -60, 1, -44)
button.Text = "Add point"
button.TextSize = 18
button.Parent = panel

local score = 0
button.Activated:Connect(function()
    score += 1
    label.Text = "Score: " .. score
end)
```

`Activated` fires for a left click, or Enter/Space while the button is focused.
`MouseButton1Click` is the click-only variant. `Interactable = false` disables
input and gives the button the disabled look.

## 4. Layout a list

```luau
local list = Instance.new("Frame")
list.Size = UDim2.new(1, -24, 1, -52)
list.Position = UDim2.new(0, 12, 0, 44)
list.BackgroundTransparency = 1
list.Parent = panel

local layout = Instance.new("UIListLayout")
layout.FillDirection = "Vertical"
layout.Padding = UDim.new(0, 6)
layout.SortOrder = "LayoutOrder"
layout.Parent = list
```

Add children to `list`; each child's `LayoutOrder` decides its position. Use
`UIGridLayout` for a grid, `UIPadding` for insets, and `UIStroke` for borders.

## 5. Images and text input

```luau
local icon = Instance.new("ImageLabel")
icon.Size = UDim2.fromOffset(32, 32)
icon.Image = "9b2e..."
icon.BackgroundTransparency = 1
icon.Parent = panel

local box = Instance.new("TextBox")
box.Size = UDim2.new(1, -24, 0, 32)
box.PlaceholderText = "Type a name"
box.ClearTextOnFocus = false
box.Parent = panel

box.FocusLost:Connect(function(enterPressed: boolean)
    if enterPressed then
        print("name:", box.Text)
    end
end)
```

`FocusLost` passes true when Enter submitted, false when focus moved away or
Escape was pressed.

## 6. React to the surface

```luau
local ui = game:GetService("UiService")
local surface = ui:GetSurfaceSize()

run.Heartbeat:Connect(function()
    if ui:IsPointerOverUi() then
        -- suppress game input, e.g. camera look
    end
end)
```

`GetSurfaceSize` is the window or editor viewport in UI pixels.
`IsPointerOverUi` is true while the pointer is over an active UI object;
`IsTextBoxFocused` tells you when typing should win.

## Notes

- `AbsolutePosition` and `AbsoluteSize` update after the layout pass, one frame
  behind a property change.
- UI is drawn over the rendered scene, in the same frame, after the World.
- In the editor, select UI objects in Explorer or the viewport to edit basic
  properties; build complex layouts from Luau.
)DOC"
            },
            {
                "world-tutorial", "Tutorial: terrain and effects", "Tutorials",
                R"DOC(# Tutorial: terrain and effects

This builds a small island with trees, grass, a blood effect, and a vignette.

## 1. Terrain

```luau
local terrain = Instance.new("Terrain")
terrain.Size = 256
terrain.Resolution = 513
terrain.Height = 28
terrain.HillScale = 44
terrain.Seed = 19
terrain.FlatRadius = 10
terrain.Parent = game.World
```

Terrain is centred on the origin. `GetHeight(x, z)` and `GetNormal(x, z)` let
scripts place objects on the surface.

```luau
local y = terrain:GetHeight(12, -8)
```

## 2. Trees

Import a tree model whose nodes are named `Pine_LOD0`, `Pine_LOD1`, and
`Pine_LOD2`, then:

```luau
local forest = Instance.new("Forest")
forest.TreeAsset = "6f0c0f4e-..."
forest.Count = 250
forest.Seed = 5
forest.MinScale = 0.8
forest.MaxScale = 1.3
forest.MaxSlope = 32
forest.ClearRadius = 8
forest.Lod1Distance = 50
forest.Lod2Distance = 120
forest.BillboardDistance = 260
forest.DrawDistance = 520
forest.Parent = terrain
```

`GetTreesNear(position, radius)` returns trunks for collision. Place a landmark
tree by hand with `PlaceTree(position, scale, yaw, variant)`.

## 3. Grass

```luau
local grass = Instance.new("Grass")
grass.Density = 22
grass.Radius = 55
grass.Flowers = 0.25
grass.BladeHeight = 0.3
grass.Color = Color3.new(0.2, 0.34, 0.12)
grass.WindSway = 0.12
grass.Parent = terrain
```

`Interact` bends blades temporarily; `Stain` leaves persistent blood. Clear
both when resetting a scene.

## 4. Fluid

```luau
local fluid = Instance.new("Fluid")
local honey = Instance.new("FluidMaterial")
honey.Preset = "Honey"
honey.Parent = fluid
fluid.Parent = game.World

-- A slow pour: 8 mm across, 20 ml a second, for four seconds.
fluid:EmitStream(Vector3.new(0, 2, 0), Vector3.new(0, -1, 0), 0.008, 2e-5, 4)
```

The liquid is simulated on the GPU against parts and terrain. `Impacted`
fires where it strikes something; use it to stain grass or play sounds.

## 5. Screen effects

```luau
local bloom = Instance.new("BloomEffect")
bloom.Intensity = 0.25
bloom.Size = 0.5
bloom.Parent = game.World

local vignette = Instance.new("Vignette")
vignette.Intensity = 0.35
vignette.Radius = 0.55
vignette.Softness = 0.5
vignette.Blur = 0.1
vignette.Parent = game.World
```

The first enabled post effect of each class applies. Vignettes stack in the
order added.

## 6. Sculpt in the editor

Select the Terrain, open World Tools, enable **Sculpt terrain**, and drag in
the viewport. Shift inverts raise/lower. Radius and strength are brush settings;
strokes are undoable and saved with the scene. Clear sculpt edits before
changing resolution.

## Performance

- Grass density and radius are fill-rate costs; start low and raise.
- Forest draw distance and billboard distance trade silhouettes for fill.
- Fluid `MaxParticles` bounds simulation and draw cost (65536 particles per World at most).
- Use the editor's physics debug draw to check terrain and tree collisions.
)DOC"
            },
            {
                "debugging", "Debugging and diagnostics", "Tutorials",
                R"DOC(# Debugging and diagnostics

## Breakpoints

Click in the gutter left of a line number to set a breakpoint. Press **F5** to
Play. When the script reaches it, the editor pauses the VM and keeps drawing
UI-only frames.

- **F9** Continue.
- **F10** Step Over.
- **F11** Step Into.
- **Shift+F11** Step Out.
- **Break** pauses at the next interrupt point.
- **Break on Error** pauses on unhandled errors with the stack intact.

The Debugger panel shows the call stack, locals (with one level of table
fields), and watches. Select a frame to open its source and line. The Debug
Console evaluates an expression in the selected frame with locals visible.

## Output

`print()` goes to Output, not stdout, when the editor is attached. Errors are
reported with `file.luau:line` links; click one to open the buffer. Filter by
Info/Warning/Error or type in the filter box. The status bar shows the last
error.

## Language service

Diagnostics, completion, hover, and go-to-definition are answered in-process by
the same Luau revision the VM runs. The definitions file is loaded as strict
API. Hover shows a type; **F12** or Ctrl/Cmd-click goes to a definition.
Completion includes project asset IDs at supported sites.

## Script errors

An error disables the connection that raised it; other connections keep
running. The message includes a source and line when available. If a script
hits the execution budget, the error is `script execution budget exceeded`;
look for a loop that never yields. `task.wait()` is a cooperative yield.

## Physics diagnostics

View ribbon or Viewport HUD toggles draw collision shapes, contacts, joints
(with error lines), centre of mass, and velocity. Contact points in the
viewport are the same pairs `World:GetContacts` reports.

## Recovery and external edits

Autosave writes recovery copies every two minutes, on focus loss, before Play,
and before quit. It never overwrites your files. On open, choose Restore, Keep
Both, or Discard. If a script changes on disk while your buffer is dirty, the
editor asks Reload or Keep my version.

## Performance checks

The status bar shows FPS. The viewport HUD shows camera speed and FPS. Physics
diagnostics report timings in tests and tools. Profile by toggling one system at
a time: grass density, fluid particles, shadow-casting lights, and skinned
meshes are the usual costs. For script cost, use `Heartbeat` counters and the
Debugger; the execution budget is a safety net, not a profiler.
)DOC"
            },
            {
                "cookbook", "Cookbook", "Examples",
                R"DOC(# Cookbook

Short, copyable patterns. Replace asset IDs with your own.

## Create a part

```luau
local part = Instance.new("Part")
part.Name = "Crate"
part.Size = Vector3.new(2, 2, 2)
part.Position = Vector3.new(0, 1, 0)
part.Color = Color3.new(0.6, 0.45, 0.25)
part.Parent = game.World
```

## Find an Instance

```luau
local model = game.World:FindFirstChild("Character")
if model then
    local head = model:FindFirstChild("Head")
    print(head and head.Name)
end

for _, descendant in game.World:GetDescendants() do
    if descendant.Name == "Target" then
        print(descendant)
    end
end
```

## Move a Model

```luau
local model = game.World:FindFirstChild("Crates") :: Model
model:PivotTo(PFrame.new(Vector3.new(10, 0, 0)))
local frame, size = model:GetBoundingBox()
print(frame.Position, size)
```

## Look at a point

```luau
local eye = Vector3.new(0, 4, 10)
local target = Vector3.new(0, 1, 0)
local rotation = Quaternion.lookAt(target - eye, Vector3.new(0, 1, 0))
part.PFrame = PFrame.new(eye, rotation)
```

## Raycast and place

```luau
local hit = game.World:Raycast(
    Vector3.new(0, 20, 0),
    Vector3.new(0, -1, 0),
    100,
    nil
)
if hit then
    local marker = Instance.new("Part")
    marker.Size = Vector3.new(0.3, 0.3, 0.3)
    marker.Position = hit.Position
    marker.BodyMode = "Static"
    marker.Parent = game.World
end
```

For a camera-directed ray, build the direction from the camera frame in your
own code; `Quaternion.lookAt` is the usual way to build the matching rotation.

## Impulse on click

```luau
local input = game:GetService("InputService")
input:RegisterAction("Push", Enum.KeyCode.E)

run.Heartbeat:Connect(function()
    if input:WasActionPressed("Push") then
        local hit = game.World:Raycast(part.Position, Vector3.new(0, 0, -1), 10, part)
        if hit and hit.Instance then
            hit.Instance:ApplyImpulse(Vector3.new(0, 0, -20))
        end
    end
end)
```

## Weld two parts

```luau
local a = Instance.new("Part")
local b = Instance.new("Part")
b.Position = Vector3.new(0, 2, 0)

local weld = Instance.new("WeldConstraint")
weld.AttachmentA = Instance.new("Attachment")
weld.AttachmentA.Parent = a
weld.AttachmentB = Instance.new("Attachment")
weld.AttachmentB.Parent = b
weld.Parent = game.World
```

For a rigid assembly, put the attachments at the same world frame and use
`WeldConstraint`; it does not need a motor target.

## Hinge a door

```luau
local door = Instance.new("Part")
door.Size = Vector3.new(0.2, 2, 1)
door.Position = Vector3.new(0, 1, 0)
door.BodyMode = "Dynamic"
door.Parent = game.World

local frame = Instance.new("Part")
frame.Size = Vector3.new(0.2, 2, 0.2)
frame.Position = Vector3.new(0, 1, -0.5)
frame.Parent = game.World

local hinge = Instance.new("HingeConstraint")
hinge.AttachmentA = Instance.new("Attachment")
hinge.AttachmentA.Position = Vector3.new(0, 0, 0.5)
hinge.AttachmentA.Parent = frame
hinge.AttachmentB = Instance.new("Attachment")
hinge.AttachmentB.Position = Vector3.new(0, 0, -0.5)
hinge.AttachmentB.Parent = door
hinge:SetLimits(true, -1.5, 0.1)
hinge.Parent = game.World
```

## Camera shake

```luau
local shake = 0
local run = game:GetService("RunService")

local function addShake(amount: number)
    shake = math.max(shake, amount)
end

run.Heartbeat:Connect(function(dt: number)
    shake = math.max(0, shake - dt * 2)
    local camera = game.Camera
    if camera and shake > 0 then
        camera.Position += Vector3.new(
            (math.random() - 0.5) * shake,
            (math.random() - 0.5) * shake,
            0
        )
    end
end)
```

## Smooth follow

```luau
local target = part.Position
local current = target

run.Heartbeat:Connect(function(dt: number)
    current += (target - current) * math.min(1, dt * 8)
    camera.Position = current + Vector3.new(0, 3, 8)
end)
```

## HUD text

```luau
local gui = Instance.new("ScreenGui")
gui.Parent = game.World
local label = Instance.new("TextLabel")
label.Size = UDim2.new(0, 240, 0, 30)
label.Position = UDim2.new(0, 12, 0, 12)
label.BackgroundTransparency = 1
label.Text = "Ready"
label.TextSize = 20
label.Parent = gui

label.Text = "Score: " .. 42
```

## One-shot sound on impact

```luau
local audio = game:GetService("AudioService")

for _, contact in game.World:GetContacts(2) do
    if contact.Impulse > 5 then
        audio:PlayOneShot("a41d...", {
            Position = contact.Position,
            Volume = math.min(1, contact.Impulse / 20),
            Pitch = 0.9 + math.random() * 0.2,
            Group = "SFX",
        })
    end
end
```

## Load a scene

```luau
game.SceneService:LoadScene("Arena")
```

The name is a file stem in `scenes/`. The load happens at the end of the frame.

## Spawn a prefab-like model

```luau
local function spawnCrate(position: Vector3): Part
    local crate = Instance.new("Part")
    crate.Size = Vector3.new(1, 1, 1)
    crate.Position = position
    crate.BodyMode = "Dynamic"
    crate.Parent = game.World
    return crate
end

for index = 1, 10 do
    spawnCrate(Vector3.new(index * 1.5 - 8, 4, 0))
end
```

## Delayed action

```luau
task.delay(2, function()
    print("two seconds later")
end)

task.spawn(function()
    while true do
        task.wait(1)
        print("tick")
    end
end)
```

## Window controls

```luau
local window = game:GetService("WindowService")
window:SetTitle("My York Game")
window:SetSize(1280, 720)
window:SetFullscreen(true)
```

## File access

`game.FileSystem` is sandboxed to the project's configured root. It can read,
write, append, list, and delete below that root; it cannot escape it.

```luau
local fs = game:GetService("FileSystem")
if fs:FileExists("save.txt") then
    print(fs:ReadFile("save.txt"))
end
fs:WriteFile("save.txt", "hello")
```
)DOC"
            },
            {
                "conventions", "Units and conventions", "Reference",
                R"DOC(# Units and conventions

Consistency prevents most physics and animation bugs.

## Units

| Quantity | Unit | Example |
|---|---|---|
| Length | metre | `Vector3.new(2, 1, 2)` |
| Mass | kilogram | `part:SetMass(12)` |
| Time | second | `run.Heartbeat:Connect(function(dt)` |
| Angle | radian | `math.rad(45)` |
| Force | newton | `part:ApplyForce(...)` |
| Torque | newton metre | constraint thresholds |
| Impulse | newton second | `part:ApplyImpulse(...)` |
| Velocity | m/s | `part.Velocity` |
| Angular velocity | rad/s | `part.AngularVelocity` |
| Density | kg/m³ | material data |
| Distance falloff | metre | `RollOffMinDistance` |

UI positions are in UI pixels and scale fractions, not metres.

## Axes

Y is up. Gravity defaults to `(0, -9.81, 0)`. `Quaternion.lookAt(forward, up)`
uses a world up vector. The editor camera and game camera both use a
right-handed frame.

## Frames

- `Position` and `PFrame` are local to the nearest positional parent.
- `WorldPFrame` is the computed world frame.
- `Model` is not positional; its children keep their frames.
- `Model.WorldPivot` is the group's pivot; `PivotTo` moves the group.

## Quaternions

`Quaternion.new(w, x, y, z)` normalizes. `fromEuler(yaw, pitch, roll)` applies
Y, then X, then Z. `lookAt(forward, up)` builds an orientation. Multiplication
composes rotations. Angles in APIs are radians.

## Time

- `PreSimulation` / `PostSimulation`: once per fixed physics tick.
- `Heartbeat`: once per rendered frame, real time.
- `RunService:SetTimeScale`: simulated seconds per real second; each fixed
  tick is unchanged.
- `task.wait` yields in game time.

## Asset IDs

Strings are UUIDs from `.yorkasset` sidecars. `"<id>#<mesh index>"` and
`"<id>#<clip name>"` select a sub-resource. Never hardcode source paths where
an ID is expected.

## Script contexts

`--!context shared|server|client` in the first lines. Default shared. A local
game runs all three. Required modules are context-checked.

## Naming and events

Signals are synchronous; `Connect` returns a `Connection`. Disconnect when the
listener should stop. Destroyed Instances invalidate their connections.
Parent changes fire `AncestryChanged`; reparenting also fires
`DescendantReparenting` on old ancestors.

## Determinism

The fixed tick and substep count are stable. Do not use frame time as a
simulation input; accumulate `deltaSeconds` for presentation only. Apply
forces in `PreSimulation`, read poses in `Heartbeat`.
)DOC"
            },
            {
                "shortcuts", "Keyboard shortcuts", "Reference",
                R"DOC(# Keyboard shortcuts

Ctrl on Windows/Linux, Cmd on macOS. Shortcuts are shown in tooltips and the
menus; this is the complete list.

## File

| Shortcut | Command |
|---|---|
| Ctrl/Cmd+Shift+O | Open Project |
| Ctrl/Cmd+O | Open Scene |
| Ctrl/Cmd+N | New Scene |
| Ctrl/Cmd+S | Save focused script, or scene |
| Ctrl/Cmd+Shift+S | Save All |
| Ctrl/Cmd+Q | Quit |
| Ctrl/Cmd+B | Build |

## Edit

| Shortcut | Command |
|---|---|
| Ctrl/Cmd+Z | Undo |
| Ctrl/Cmd+Shift+Z | Redo |
| Ctrl/Cmd+C / V | Copy / Paste |
| Ctrl/Cmd+D | Duplicate |
| Delete | Delete selection |
| Ctrl/Cmd+A | Select All |
| Ctrl/Cmd+G | Group |
| Ctrl/Cmd+U | Ungroup |
| F2 | Rename |

## Tools

| Shortcut | Command |
|---|---|
| 1 | Select |
| 2 | Move |
| 3 | Rotate |
| 4 | Scale |
| Ctrl/Cmd+L | Toggle local space |

## Test and debug

| Shortcut | Command |
|---|---|
| F5 | Play / Continue |
| F8 | Run |
| F6 | Pause |
| Shift+F5 | Stop |
| F9 | Continue |
| F10 | Step Over |
| F11 | Step Into |
| Shift+F11 | Step Out |
| F12 | Go to definition (script editor) |

## Documentation

| Shortcut | Command |
|---|---|
| F1 | Context-sensitive Documentation |

## Viewport

| Input | Action |
|---|---|
| Right mouse drag | Look |
| WASD | Fly (while looking) |
| Shift | Faster |
| Mouse wheel | Move forward/back |
| F | Frame selection |
| Gizmo drag | Transform with snap |

## Text editor

| Input | Action |
|---|---|
| Ctrl/Cmd+Space | Completion (when the widget offers it) |
| Ctrl/Cmd+click | Go to definition |
| F12 | Go to definition |
| Gutter click | Toggle breakpoint |
| Tab / Shift+Tab | Indent / outdent |
)DOC"
            },
            {
                "luau-overview", "Luau API overview", "Reference",
                R"DOC(# Luau API overview

The **Luau API** tab is a reference generated from
`engine/types/YorkEngine.d.luau`, the same file the editor's analysis loads.
It lists every class, property, method, signal, global, enum, and exported type
the VM exposes. Signatures are exact; descriptions come from the definitions
file's comments and York's curated notes.

## Reading a class page

A class page shows its summary, its base class, whether it is creatable with
`Instance.new`, and its members grouped into properties, methods, and events.
Read-only properties are marked. Inherited members are shown separately; click
a base class to follow the chain.

`YorkInstance` is the base of every Instance: `Name`, `Parent`, `Destroy`,
`GetChildren`, `GetDescendants`, `FindFirstChild`, `IsDescendantOf`.

## Globals

| Global | Purpose |
|---|---|
| `Vector3` | 3D vector constructor and native vector values |
| `Vector2` | 2D vector with Z = 0 |
| `Quaternion` | rotations: `new`, `fromEuler`, `fromAxisAngle`, `lookAt`, `alignY` |
| `PFrame` | position + rotation |
| `Color3` | RGB colour, components 0–1 |
| `UDim`, `UDim2` | UI scale/offset sizes and positions |
| `Instance` | `Instance.new(className)` |
| `game` | the service table |
| `task` | spawn, defer, delay, wait, cancel, synchronize, desynchronize |
| `Enum` | key codes, mouse buttons, action states, priorities, axes |

`Instance.new` accepts the creatable classes listed under **Instance classes**
in the API navigation. It returns the typed class.

## Services

| Service | Access |
|---|---|
| World | `game.World` |
| Camera | `game.Camera` (may be nil) |
| InputService | `game.InputService` or `GetService` |
| WindowService | `game.WindowService` or `GetService` |
| FileSystem | `game.FileSystem` or `GetService` |
| AudioService / Audio | `game.AudioService`, `game.Audio`, or `GetService` |
| UiService | `game.UiService` or `GetService` |
| SceneService | `game.SceneService` or `GetService` |
| NetworkService / Net | `game.Net` or `game.NetworkService`; see **Multiplayer** |
| ShellService | `game.ShellService`: the engine's own interface (F9 panel, kick notice) |
| RunService | `game:GetService("RunService")` |

## Instance classes

Classes are grouped by what they do:

- **World**: World, Folder, Model, Part, MeshPart, Attachment, Camera, Light,
  Sound, Terrain, Forest, Grass, Fluid, FluidMaterial.
- **Constraints**: Weld, BallSocket, Hinge, Prismatic, Spring, Motor.
- **Effects**: Vignette, Bloom, Exposure, SunRays, DepthOfField,
  AmbientOcclusion, MotionBlur.
- **UI**: ScreenGui, Frame, TextLabel, TextButton, TextBox, ImageLabel,
  ImageButton, ScrollingFrame, UICorner, UIStroke, UIPadding, UIListLayout,
  UIGridLayout, UISizeConstraint, UIAspectRatioConstraint.
- **Animation**: Animator; AnimationTrack values are returned by
  `LoadAnimation`.

## Types

`export type` aliases describe strings and tables: `BodyMode`, `ScaleType`,
`TextXAlignment`, `AutomaticSize`, `ActionBinding`, and others.
They appear under **Types** in the API navigation and are accepted anywhere
the signatures mention them.

## Enums

`Enum.KeyCode` covers letters, digits, punctuation, function keys, keypad,
gamepad buttons, and mouse buttons. `Enum.InputActionState`,
`Enum.MouseBehavior`, `Enum.AnimationPriority`, and `Enum.GamepadAxis` are the
other groups. Enums are strings at the API boundary; use the `Enum` table.

## Conventions

- Angles are radians.
- Quaternions are `(w, x, y, z)`.
- Asset strings are stable UUIDs, not paths.
- `Signal` / `StepSignal` / `ActionSignal` values are events; call `Connect`.
- Functions shown as `Name(args): Return` are called with `:`, e.g.
  `part:ApplyImpulse(...)`.
- Read-only properties cannot be assigned; the API page marks them.

## Search

Type in the search box to match guide titles, class names, member names,
member summaries, globals, enums, and types. Click a result to jump. **F1**
opens this reference at the selected Instance's class when there is one.
)DOC"
            },
            {
                "troubleshooting", "Troubleshooting", "Reference",
                R"DOC(# Troubleshooting

## The script does not run

- Is it `main.luau`? Only the entry script starts automatically. Other files
  are modules and need `require`.
- Did you press **Play**, not **Run**? Run simulates physics only; scripts are
  skipped.
- Check Output for a `file.luau:line` error. Click the link to open the buffer.
- If the script hit the execution budget, look for a loop without
  `task.wait()`.

## `require` fails

- Names are relative to `src/` and omit `.luau`: `require("combat/hitbox")`.
- `..`, absolute paths, and paths that escape `src/` are rejected.
- Cyclic requires are errors.
- A module whose `--!context` is excluded from this launch cannot be required.

## An asset does not load

- Use the ID from the `.yorkasset` sidecar, not the source path.
- For animation, use `"<id>#<clip>"` when the clip is not the first.
- Reimport in Asset Manager if the source changed; the ID stays.
- Check that the sidecar and source are in the same folder and both present.

## Play shows the wrong thing

- Stop restores the pre-play snapshot; save authored edits before Play if you
  want them kept.
- The open scene is what Play uses. If the startup scene differs, use **File >
  Use as Startup Scene** or open the intended scene.
- Run keeps the edit camera; Play uses the game camera.

## Physics jitter or tunneling

- Move dynamic bodies by setting `Velocity` in `PreSimulation`, not by writing
  `Position` every frame.
- Use `SetContinuousCollision(true)` for fast, small bodies.
- Increase damping for stacks that never settle.
- Check collision groups: parts in one non-zero group ignore each other.
- Keep fixed tick and substeps consistent; changing them changes behaviour.

## UI does not receive clicks

- Is the object `Visible`, `Active`, and `Interactable`?
- Is another object with a higher `ZIndex` or `DisplayOrder` covering it?
- Is the pointer over active UI? `UiService:IsPointerOverUi()`.
- `AbsolutePosition` / `AbsoluteSize` update after layout, one frame late.

## No audio

- Check the asset ID, `Volume`, group volume, and listener distance.
- A one-shot returns false when out of earshot or over the voice limit.
- `IsDeviceAvailable()` is false on a headless host.
- Pause suspends audio; Stop resets the VM and sound state.

## The editor feels slow

- Lower Grass `Density` / `Radius`, Fluid `MaxParticles`, Forest
  `DrawDistance`, and shadow-casting light count.
- Close the Documentation panel or other heavy panels? ImGui panels are cheap;
  the scene is the cost.
- Check the status bar FPS and the viewport HUD.

## I cannot find a class or method

- Use the **Luau API** tab and search for the member name.
- F1 with the object selected opens its class page.
- Editor-only classes (Sky, Atmosphere, Clouds) are not Luau classes; their
  guides are under Engine / Rendering and World Tools. The engine-owned
  `Observer` is a Luau Instance used to switch the render camera.
- If a member is missing from the definitions, it is not exposed to Luau yet;
  the reference is generated from the definitions, not from hopes.

## Recovering work

Autosave recovery lives in `.york/recovery/`. On open, choose Restore, Keep
Both, or Discard. Recovery never overwrites your files; if in doubt, Keep Both
and compare.
)DOC"
            },
        };
    }
}
