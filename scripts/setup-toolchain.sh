#!/usr/bin/env bash
# One-time setup of a Linux -> Windows (clang-cl + xwin) cross toolchain for building
# the SKSE plugin on SteamOS. Creates an Arch distrobox named "skyrim-build".
# Run on the host (not inside the VS Code flatpak sandbox).
set -euo pipefail
BOX=skyrim-build

if ! distrobox list | grep -q "| $BOX "; then
  distrobox create --name "$BOX" --image docker.io/library/archlinux:latest --yes
fi

distrobox enter "$BOX" -- bash -euo pipefail -c '
  sudo pacman -Syu --noconfirm --needed clang lld llvm cmake ninja rust git wine curl zip unzip tar pkgconf base-devel
  # llvm-mingw builds the fxc2 shader-compiler stand-in that directxtk needs
  if [ ! -x /opt/llvm-mingw/bin/x86_64-w64-mingw32-clang ]; then
    v=20260826
    curl -fL -o /tmp/llvm-mingw.tar.xz \
      https://github.com/mstorsjo/llvm-mingw/releases/download/$v/llvm-mingw-$v-ucrt-ubuntu-22.04-x86_64.tar.xz
    sudo mkdir -p /opt/llvm-mingw
    sudo tar -xf /tmp/llvm-mingw.tar.xz -C /opt/llvm-mingw --strip-components=1
  fi
  export PATH="$HOME/.cargo/bin:$PATH"
  command -v xwin >/dev/null || cargo install xwin --version 0.10.0 --locked
  if [ ! -d "$HOME/xwin-out/VC" ] && [ ! -d "$HOME/xwin-out/vc" ]; then
    mkdir -p ~/xwin-cache ~/xwin-out
    xwin --accept-license --http-retry 10 --cache-dir ~/xwin-cache splat \
      --output ~/xwin-out --include-debug-libs \
      --use-winsysroot-style --preserve-ms-arch-notation
  fi
  if [ ! -x "$HOME/.local/share/vcpkg/vcpkg" ]; then
    git clone https://github.com/microsoft/vcpkg ~/.local/share/vcpkg
    ~/.local/share/vcpkg/bootstrap-vcpkg.sh -disableMetrics
  fi
  echo "toolchain ready"
'
