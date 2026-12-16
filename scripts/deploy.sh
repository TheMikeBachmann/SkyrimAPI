#!/usr/bin/env bash
# Copy a built package (folder containing Data/) into the Skyrim install.
# Keeps an existing SkyrimAPI.json so your token survives redeploys.
set -euo pipefail
PKG="${1:?usage: deploy.sh <package-dir>}"
GAME="${SKYRIM_DIR:-$HOME/.local/share/Steam/steamapps/common/Skyrim Special Edition}"
DEST="$GAME/Data/SKSE/Plugins"
mkdir -p "$DEST"
cp -v "$PKG/Data/SKSE/Plugins/SkyrimAPI.dll" "$DEST/"
[ -f "$PKG/Data/SKSE/Plugins/SkyrimAPI.pdb" ] && cp -v "$PKG/Data/SKSE/Plugins/SkyrimAPI.pdb" "$DEST/" || true
[ -f "$DEST/SkyrimAPI.json" ] || cp -v "$PKG/Data/SKSE/Plugins/SkyrimAPI.json" "$DEST/"
