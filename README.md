# YorkEngine

## Building

YorkEngine builds on macOS, Windows and Linux with CMake 3.25+ and a C++20
compiler (Apple Clang, MSVC 2022, GCC 13+ or Clang 16+). Dependencies come
from the system when installed and are otherwise fetched and built by CMake.

| Platform | Install first |
|---|---|
| macOS | `brew install cmake ninja glfw glm shaderc vulkan-loader molten-vk` |
| Ubuntu / Debian | `sudo apt install cmake ninja-build libglfw3-dev libglm-dev libdbus-1-dev libvulkan-dev libshaderc-dev` |
| Windows | Visual Studio 2022 (Desktop C++), CMake, Python 3, and a GPU driver with Vulkan 1.3. The Vulkan SDK or vcpkg are optional. |

```sh
cmake --preset release            # Windows: cmake --preset windows-msvc
cmake --build --preset release    # Windows: cmake --build --preset windows-msvc
ctest --preset release
```

Presets put their build trees in `out/build/<preset>`. The `player` preset
builds only the engine and the `york-player` runtime that games ship with.

Without system packages, the build fetches GLFW (static) and GLM. Without a
Vulkan SDK it fetches the Vulkan headers and builds shaderc from source,
which takes a while the first time.

On Linux, building GLFW from source needs the X11 and Wayland development
packages (`libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev
libwayland-dev libxkbcommon-dev wayland-protocols`).

The `dist` preset is what releases are built with: it ignores installed
libraries, builds every dependency from source and links it in, so the result
runs on other machines (macOS 13.3+, Linux with glibc 2.39+, Windows 10+).

## Releasing

Every push to `main` builds, tests and packages Linux and Windows (x64 and
arm64) and macOS (one universal package) in GitHub Actions. To publish:

1. Set the version in `CMakeLists.txt` (`project(YorkEngine VERSION ...)`) and push it.
2. `git tag v0.0.1 && git push origin v0.0.1`, with that same version.

The Release workflow runs the same jobs and publishes a GitHub release with
`SHA256SUMS` only if every platform passed. Running the workflow by hand does
everything except publish.

## Building games for other platforms

`york build <project> <out> --target windows-x64` builds for that platform from
any other: `macos` (universal), `windows-x64`, `windows-arm64`, `linux-x64`,
`linux-arm64`, or `all`. Repeat `--target` for several. No compiler or SDK is
needed. The other platform's runtime is downloaded once from the GitHub release
of the same version as `york`, checked against `SHA256SUMS`, and cached;
`YORK_PLAYERS` names another folder or URL to take the runtimes from.

- On Windows, macOS and Linux games come out as a `.tar`, because Windows cannot
  mark a file as executable. Extract it on the target machine.
- Only a game for the machine you are on is launched to check it. Try the others
  on their own platform.
- macOS games are signed ad hoc, not notarized: a downloaded one has to be
  allowed once in System Settings > Privacy & Security.

## Installing the `york` CLI

`york` and `york-editor` are self-contained: each carries the `york-player`
runtime that built games wrap, the engine shaders, the editor fonts and the
Luau definitions inside itself. Install them anywhere on your `PATH`;
`york build` no longer needs a `york-player` beside it. On first use the
runtime is unpacked once into a per-user cache (`~/Library/Caches/York`,
`~/.cache/york`, or `%LOCALAPPDATA%\York\Cache`). To use a specific player
instead, set `YORK_PLAYER=/path/to/york-player`.

**macOS**

```sh
./install.sh --deps        # Homebrew packages, then build and install into ~/.local
# or: ./install.sh --prefix /usr/local
```

**Linux** (apt, dnf or pacman)

```sh
./install.sh --deps        # system packages (sudo), then build and install into ~/.local
```

**Windows** (Visual Studio 2022 with "Desktop development with C++", CMake, Python 3)

```powershell
powershell -ExecutionPolicy Bypass -File .\install.ps1      # installs to %LOCALAPPDATA%\York\bin and adds it to PATH
```

The scripts run `cmake --preset release` (Windows: `windows-msvc`), build
`york` and `york-editor`, and `cmake --install` them (component `York`) into
`<prefix>/bin`, with `YorkEngine.d.luau` in `<prefix>/share/york`. Each
prints the line to add to your shell profile if `<prefix>/bin` is not on
`PATH`. To do it by hand from any build tree:
`cmake --install out/build/release --prefix <prefix> --component York`.

## Testing your game

`york test <project>` runs every `tests/**/*.test.luau` file in a project.
Each test boots a real engine (the real World, physics and network, and your
project's startup scene and entry script), runs, and is torn down.

```luau
local T = require("york/test")

T.describe("combat", function()
    T.test("a dropped ball lands", { scenario = "server" }, function(t)
        local ball = Instance.new("Part")
        ball.BodyMode = "Dynamic"                   -- Parts are static by default
        ball.Position = Vector3.new(0, 10, 0)
        ball.Parent = game.World
        t:wait(2)                                   -- simulated seconds
        t:expect(ball.Position.Y):toBeLessThan(10)
    end)

    T.test("every client sees the server's part", { scenario = "network", clients = 4 }, {
        server = function(t)
            local p = Instance.new("Part"); p.Name = "Beacon"; p.Parent = game.World
            t:barrier("made")
        end,
        client = function(t, index)
            t:barrier("made")
            t:waitUntil(function() return game.World:FindFirstChild("Beacon") end, 5)
        end,
    })
end)
```

- **Scenarios**: `standalone` (default; one local game), `server` (a
  dedicated server alone, headless: only shared and server scripts load),
  `client` (a client's half alone: only shared and client scripts load),
  `network` (one server plus `clients` = 1..16 clients over localhost, each
  with its own World and VM).
- **Speed**: `speed = "asap"` (default) runs frames back to back;
  `"realtime"` paces them to the wall clock. Either way every frame is 1/60 s
  of game time and physics ticks at its fixed 1/240 s, and `task.wait`,
  animation and the network clock follow game time. The game sees the same
  thing at either speed; ASAP only stops waiting between frames. Override it
  for a run with `--speed asap|realtime`, or mid-test with `t:setSpeed(...)`.
- **Options**: `timeout` (simulated seconds, default 30), `setup`
  (`"project"` startup scene + entry script, `"scene"`, or `"empty"`),
  `workers` (physics threads; the default 1 is bit-reproducible).
- **In a test**: `t:wait`, `t:waitFrames`, `t:waitUntil(fn, timeout)`,
  `t:barrier(name)`, `t:set` / `t:get` / `t:waitFor(key)` (values shared
  across processes), `t:screenshot(name, camera?)`, `t:time()`, `t:fail`,
  `t:skip`, and `t:expect(v)` / `T.expect(v)` with `toBe`, `toEqual`,
  `toBeCloseTo`, `toBeGreaterThan(OrEqual)`, `toBeLessThan(OrEqual)`,
  `toBeNil`, `toBeTruthy`, `toBeFalsy`, `toBeA`, `toContain`, `toMatch`,
  `toHaveLength`, `toThrow`, and `.never` to negate. Plus `T.beforeEach`,
  `T.afterEach` and `T.skip`.
- **Command line**: `york test <project> [filter...] [--speed asap|realtime]
  [--out DIR] [--junit FILE] [--list] [--verbose] [--show]`. Exit code 0
  means all passed, 1 a failure, 77 everything skipped. `--show` opens the
  windows so you can watch (pair it with `--speed realtime`). Images go to
  `<project>/.york/test-out/<test>/<participant>/`.

## Screenshots from Luau

`game.Graphics:Capture(camera?, width?, height?, includeUi?)` renders one
frame of the World from any `Camera` (parented or not; `nil` means the current
camera) into an offscreen image and returns an `Image` (`Width`, `Height`,
`GetPixel(x, y)`, `Average()`, `Difference(other)`, `Save(path)`).
`game.Graphics:Screenshot(path, camera?, width?, height?)` captures and saves
a PNG in one call. Paths are relative to the project folder (the test output
folder under `york test`). The window's own view is unaffected. A headless
server has no renderer, so it raises an error.

## Documentation

YorkEditor has in-app documentation. Press **F1** or open **Help >
Documentation** to browse engine guides, tutorials, examples, a keyboard
shortcut reference, and a searchable Luau API reference generated from
`engine/types/YorkEngine.d.luau`. F1 is context-sensitive: with an Instance
selected it opens that class; otherwise, while a script has focus, it opens
the scripting guide. The Properties, Explorer, World Tools, and Asset Manager
panels link to the relevant page, and the home screen has direct shortcuts to
the guides, the Luau API, and the first-project tutorial.

## Scenes

In the editor, save a scene and choose **File > Use as Startup Scene** to load
it before `main.luau` in a built game. Use **New Scene** and **Open Scene** to
create and edit other scenes. Save edits before building; Play uses the open
scene, and Stop restores it.

From Luau, request a saved scene by its name (without `.yorkscene`):

```luau
game.SceneService:LoadScene("Arena")
```

This replaces the authored World at the end of the frame; the engine camera
and observer survive. Only scenes saved directly in `scenes/` are available,
in both editor Play and built games. Invalid names and missing scenes raise a
script error; malformed scenes report an error in the output and leave the
current World intact. If multiple requests occur in one frame, the last wins.
This does not restart the script VM or disconnect global callbacks.

In the editor's Luau buffers, asset completion suggests registered project
asset IDs inside `MeshAsset`, `SoundAsset`, and `Image` assignments and the
first `Animator:LoadAnimation` argument. Type a source filename prefix or ID
prefix to filter the list; the Asset Manager shows each ID alongside its file.
Imports and removals appear in completion after up to one second. Standalone
registered images are included in game packs for use by UI image objects.

For basic UI authoring, insert a ScreenGui and add Frame, text, or image objects
under it using the Explorer. Their position, size, anchor, content, and basic
appearance can be edited in the Inspector and saved with the scene; the viewport
shows the UI overlay. Click a visible UI element in the viewport or select it in
Explorer to outline it and edit its size, text, text size, and colors in Properties.
Import a TTF or OTF in Asset Manager to select it in the Font control; imported
fonts are included in game builds. This is not a complete UI editor: layout
modifiers and other UI-specific properties are not yet supported by scene
serialization, and editor viewport pointer interaction is not forwarded to the
game UI.

Open **World Tools** to add or select terrain, sky, atmosphere, clouds, and
screen effects, then edit their Properties while the viewport renders the scene.
Select a Terrain, enable **Sculpt terrain** in World Tools, and drag in the
viewport to raise or lower it. Radius and strength control the brush; Shift
inverts its direction. Strokes are undoable and saved with the scene. Clear
sculpt edits before changing terrain resolution. Atmosphere and clouds require
a Sky.

Select an imported asset in **Asset Manager** to inspect it. Models show a
rotatable, sampled wireframe and optional rest-pose rig, plus joint and animation
metadata. Images show a preview; audio shows format information and can be
played or stopped without playing the scene. Select a model's clip and press
**Animate** to open the **Animation** panel, which plays the clip on the file's
rig or any compatible skinned MeshPart in the scene and lists each rig's
matched joint count. **Create / Edit** authors clips in-house in a dope sheet
modelled on Roblox's Animation Editor: bind a scene rig, pose joints at the
playhead, and edit keys on a track-per-joint timeline (expand a joint for its
Position / Rotation / Scale tracks). Click or box-select keys, drag them to
retime with frame snapping, right-click for copy, paste, delete and
interpolation, and double-click a track to key it at the playhead. Space plays,
arrows step frames, Delete removes selected keys, Ctrl+wheel zooms. Save writes a
`.yorkanim` project asset. Saved clips load at runtime
with `Animator:LoadAnimation("<asset id>")`. Model materials are not previewed
in this viewer.
