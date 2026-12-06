#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VENDOR="$ROOT/wasm/static/vendor"
THREE_VERSION="0.163.0"
ESBUILD_VERSION="0.24.2"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

command -v npm >/dev/null || { echo "::error::npm is required to build the pinned Three.js browser bundle." >&2; exit 1; }
command -v node >/dev/null || { echo "::error::Node.js is required to build the pinned Three.js browser bundle." >&2; exit 1; }

echo "Installing pinned Three.js r163 and esbuild in a temporary build directory."
npm install --prefix "$TMP" --no-save --no-audit --no-fund --ignore-scripts \
  "three@$THREE_VERSION" "esbuild@$ESBUILD_VERSION"

THREE_ENTRY="$TMP/node_modules/three/build/three.module.js"
ESBUILD="$TMP/node_modules/esbuild/bin/esbuild"
test -s "$THREE_ENTRY"
test -s "$ESBUILD"

node "$ESBUILD" "$THREE_ENTRY" \
  --bundle \
  --format=iife \
  --global-name=THREE \
  --target=chrome69 \
  --minify \
  --outfile="$VENDOR/three-r163.min.js"

test -s "$VENDOR/three-r163.min.js"
if grep -Eq 'WebGL1Renderer|experimental-webgl' "$VENDOR/three-r163.min.js"; then
  echo "::error::Generated Three.js bundle contains a WebGL 1 renderer/context path." >&2
  exit 1
fi
echo "Generated Three.js r163 classic browser bundle for Chromium 69."
