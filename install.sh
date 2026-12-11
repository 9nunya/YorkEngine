#!/usr/bin/env bash
# Builds YorkEngine from this checkout and installs `york` and `york-editor`
# (macOS and Linux). Each binary carries the york-player runtime,
# shaders and fonts inside itself, so the install is just those two files
# plus the Luau type definitions. (`york test` runs Luau tests.)
#
#   ./install.sh                     install into ~/.local (bin/ and share/york/)
#   ./install.sh --prefix /usr/local install somewhere else (may need sudo)
#   ./install.sh --deps              also install the system build dependencies first
#   ./install.sh --build-dir DIR     reuse/keep a build tree (default out/build/release)
set -euo pipefail

prefix="${PREFIX:-$HOME/.local}"
install_deps=0
build_dir=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix) prefix="${2:?--prefix needs a directory}"; shift 2 ;;
    --prefix=*) prefix="${1#*=}"; shift ;;
    --deps) install_deps=1; shift ;;
    --build-dir) build_dir="${2:?--build-dir needs a directory}"; shift 2 ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "install.sh: unknown option $1" >&2; exit 2 ;;
  esac
done

root="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$root"

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }
need() { command -v "$1" >/dev/null 2>&1; }

if [[ $install_deps -eq 1 ]]; then
  case "$(uname -s)" in
    Darwin)
      need brew || { echo "Homebrew is required: https://brew.sh" >&2; exit 1; }
      say "Installing build dependencies with Homebrew"
      brew install cmake ninja glfw glm shaderc vulkan-loader molten-vk
      ;;
    Linux)
      if need apt-get; then
        say "Installing build dependencies with apt"
        sudo apt-get update
        sudo apt-get install -y build-essential cmake ninja-build python3 libglfw3-dev libglm-dev libdbus-1-dev \
          libvulkan-dev libshaderc-dev mesa-vulkan-drivers \
          libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libwayland-dev libxkbcommon-dev wayland-protocols
      elif need dnf; then
        say "Installing build dependencies with dnf"
        sudo dnf install -y gcc-c++ cmake ninja-build python3 glfw-devel glm-devel dbus-devel vulkan-loader-devel \
          libshaderc-devel mesa-vulkan-drivers libX11-devel libXrandr-devel libXinerama-devel libXcursor-devel \
          libXi-devel wayland-devel libxkbcommon-devel wayland-protocols-devel
      elif need pacman; then
        say "Installing build dependencies with pacman"
        sudo pacman -S --needed --noconfirm base-devel cmake ninja python glfw glm dbus vulkan-icd-loader \
          vulkan-headers shaderc libx11 libxrandr libxinerama libxcursor libxi wayland libxkbcommon wayland-protocols
      else
        echo "install.sh: unknown package manager; install the packages listed in README.md, then rerun" >&2
        exit 1
      fi
      ;;
    *) echo "install.sh: use install.ps1 on Windows" >&2; exit 1 ;;
  esac
fi

for tool in cmake ninja; do
  need "$tool" || { echo "install.sh: '$tool' not found (rerun with --deps, or see README.md)" >&2; exit 1; }
done

say "Configuring (Release)"
if [[ -n "$build_dir" ]]; then
  cmake -S . -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
else
  build_dir="out/build/release"
  cmake --preset release
fi

say "Building york and york-editor"
cmake --build "$build_dir" --target york york-editor

say "Installing into $prefix"
mkdir -p "$prefix"
cmake --install "$build_dir" --prefix "$prefix" --component York

bin="$prefix/bin"
say "Installed: $bin/york, $bin/york-editor"
"$bin/york" 2>&1 | head -n 1 || true
case ":$PATH:" in
  *":$bin:"*) ;;
  *)
    shell_rc="$HOME/.profile"
    case "${SHELL:-}" in
      */zsh) shell_rc="$HOME/.zshrc" ;;
      */bash) shell_rc="$HOME/.bashrc" ;;
      */fish) shell_rc="$HOME/.config/fish/config.fish" ;;
    esac
    echo
    echo "$bin is not on your PATH. Add it with:"
    if [[ "$shell_rc" == *fish* ]]; then
      echo "  fish_add_path $bin"
    else
      echo "  echo 'export PATH=\"$bin:\$PATH\"' >> $shell_rc && source $shell_rc"
    fi
    ;;
esac
