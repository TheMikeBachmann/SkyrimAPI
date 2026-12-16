#!/usr/bin/env bash
# Cross-compile the plugin on Linux (inside the skyrim-build distrobox, which
# scripts/setup-toolchain.sh creates). Usage: scripts/build.sh [--deploy]
set -euo pipefail
cd "$(dirname "$0")/.."

if [ -z "${CONTAINER_ID:-}" ] && command -v distrobox >/dev/null; then
  exec distrobox enter skyrim-build -- "$PWD/scripts/build.sh" "$@"
fi

export VCPKG_ROOT="${VCPKG_ROOT:-$HOME/.local/share/vcpkg}"
export PATH="$HOME/.cargo/bin:$PATH"
export LLVM_MINGW_BIN="${LLVM_MINGW_BIN:-/opt/llvm-mingw/bin}"

cmake --preset linux-clangcl
cmake --build --preset linux-clangcl

if [ "${1:-}" = "--deploy" ]; then
  "$PWD/scripts/deploy.sh" build/linux-clangcl/package
fi
