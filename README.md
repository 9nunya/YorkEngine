# YorkEngine

![YorkEngine](YorkEngine.webp)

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
