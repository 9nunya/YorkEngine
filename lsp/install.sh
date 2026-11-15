#!/usr/bin/env bash
set -euo pipefail

here=$(cd -P "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(dirname "$here")
prefix=${YORK_LSP_PREFIX:-"$HOME/.local"}
bin_dir="$prefix/bin"
libexec_dir="$prefix/libexec/york-lsp"
share_dir="$prefix/share/york-lsp"

if [[ -n "${YORK_LSP_BUILD_DIR:-}" ]]; then
    build_dir=$YORK_LSP_BUILD_DIR
elif [[ $(uname -s) == Darwin ]]; then
    build_dir="$HOME/Library/Caches/YorkEngine/lsp-build"
else
    build_dir="${XDG_CACHE_HOME:-$HOME/.cache}/york-lsp/build"
fi

case "$build_dir" in
    "$repo"|"$repo"/*)
        echo "york-lsp: build directory must be outside the repository" >&2
        exit 1
        ;;
esac

command -v cmake >/dev/null || {
    echo "york-lsp: cmake is required" >&2
    exit 1
}

echo "Building york-lsp in $build_dir"
cmake -S "$here" -B "$build_dir" \
    -DCMAKE_BUILD_TYPE=Release \
    -DLSP_WERROR=OFF
cmake --build "$build_dir" --target Luau.LanguageServer.CLI --config Release \
    --parallel "${YORK_LSP_JOBS:-4}"

install -d "$bin_dir" "$libexec_dir" "$share_dir"
install -m 755 "$build_dir/luau-lsp" "$libexec_dir/luau-lsp"
install -m 755 "$here/york-lsp" "$bin_dir/york-lsp"
install -m 644 "$repo/engine/types/YorkEngine.d.luau" "$share_dir/YorkEngine.d.luau"
install -m 644 "$here/settings.json" "$share_dir/settings.json"

if ! command -v york-lsp >/dev/null 2>&1; then
    case ":${PATH:-}:" in
        *":$bin_dir:"*) ;;
        *)
            case "$(basename "${SHELL:-}")" in
                zsh) profile="$HOME/.zshrc" ;;
                bash) profile="$HOME/.bashrc" ;;
                *) profile="" ;;
            esac
            if [[ -n "$profile" ]] && ! grep -Fqx "# york-lsp" "$profile" 2>/dev/null; then
                printf '\n# york-lsp\nexport PATH="%s:$PATH"\n' "$bin_dir" >> "$profile"
                echo "Added $bin_dir to PATH in $profile; open a new shell to use york-lsp."
            else
                echo "Add $bin_dir to PATH to use york-lsp." >&2
            fi
            ;;
    esac
fi

"$libexec_dir/luau-lsp" --help >/dev/null
echo "Installed $bin_dir/york-lsp"
echo "Definitions: $share_dir/YorkEngine.d.luau"
echo "Re-run this script after engine/types/YorkEngine.d.luau changes."
