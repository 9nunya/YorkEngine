# York Luau language server

York's server builds on [luau-lsp](https://github.com/JohnnyMorganz/luau-lsp), pinned in `CMakeLists.txt`. It is built separately from the engine because upstream uses its own Luau revision.

## Install

From the repository root:

```sh
./lsp/install.sh
```

The script builds a Release server outside the repository and installs:

```text
~/.local/bin/york-lsp
~/.local/libexec/york-lsp/luau-lsp
~/.local/share/york-lsp/YorkEngine.d.luau
~/.local/share/york-lsp/settings.json
```

`york-lsp` resolves those files from its own install prefix, so it does not depend on the current working directory or on the repository checkout. If `~/.local/bin` is not on your `PATH`, the script adds it to `.zshrc` or `.bashrc` and tells you to open a new shell. Override the install location with `YORK_LSP_PREFIX`, or the build cache with `YORK_LSP_BUILD_DIR`.

The installed definition file is a snapshot of `engine/types/YorkEngine.d.luau`. Re-run `./lsp/install.sh` after changing the engine types. The launcher also accepts `YORK_LSP_SERVER`, `YORK_LSP_DEFINITIONS`, and `YORK_LSP_SETTINGS` overrides.

Configure an LSP client to run `york-lsp` (or its absolute path) over stdio, with the York project directory as the workspace. Do not add Roblox definitions or select the Roblox platform in the client. The server is launched with the new Luau type solver, matching the engine's checked definitions.

## Development build

From the repository root:

```sh
cmake -S lsp -B lsp/build -DCMAKE_BUILD_TYPE=Release -DLSP_WERROR=OFF
cmake --build lsp/build --target Luau.LanguageServer.CLI --config Release -j 4
```

Then run `lsp/york-lsp`. The same launcher falls back to `lsp/build/luau-lsp` and the repository's `engine/types/YorkEngine.d.luau` when the installed files are absent.

## Behavior

The server provides upstream diagnostics, completion, hover, signature help, navigation, and other LSP features. York imports such as `require("rig")` are resolved from `src/` in the nearest ancestor containing a `.yorkproj`, matching the runtime's `.luau` extension and path-containment rules. Open buffers are used for module analysis. Upstream require-path suggestions and auto-imports are disabled because their file-relative paths do not match York's runtime. External changes to unopened modules require the client to send LSP file-watch notifications.

This is a standalone server for external LSP clients (VS Code, Zed, Neovim). YorkEditor does not use it: the editor embeds the same analysis in-process (`editor/src/luau_language_service.cxx`) on the engine's own `Luau.Analysis`, so it needs no install and always matches the engine VM's Luau version. This server's Luau version is the one pinned by upstream luau-lsp and may differ from the engine VM. The two cannot share one binary, because linking two Luau revisions into one program would duplicate every `Luau::` symbol.
