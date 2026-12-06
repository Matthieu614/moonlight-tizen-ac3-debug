#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:?Usage: build-moonlight-web.sh <output-directory>}"
EMSDK="${EMSDK:-/opt/emscripten-release-bundle/emsdk}"
BUILD_TYPE="${BUILD_TYPE:-release}"
REPO_OWNER="${REPO_OWNER:-fidoboy}"
REPO_NAME="${REPO_NAME:-moonlight-tizen-ac3}"
DEBUG_MODE="${DEBUG_MODE:-false}"
OFFICIAL_RELEASE="${OFFICIAL_RELEASE:-false}"
LOG_SHOW_PRIVATE_DATA="${LOG_SHOW_PRIVATE_DATA:-false}"

FORCE_GAME_MODE="${FORCE_GAME_MODE:-false}"

# Verify the shared image contains the patched Embind source before any build setup or compilation.
command -v node >/dev/null || { echo "::error::Node.js is missing; the Tizen build image is incomplete." >&2; exit 1; }
command -v npm >/dev/null || { echo "::error::npm is missing; cannot generate the pinned Three.js r163 browser bundle." >&2; exit 1; }

# Generate a classic-script Three.js r163 bundle (WebGL 2 only) for the Vanta 0.5.24 effects.
bash "$ROOT/tools/build-three-vendor.sh"
embind_source="$EMSDK/fastcomp/emscripten/src/embind/embind.js"
if [[ ! -s "$embind_source" ]]; then
  echo "::error::Emscripten Embind source is missing from the selected build image: $embind_source" >&2
  echo "::error::Rebuild and republish moonlight-tizen-build-env:6.1-v5 with the Embind heap-safety patch." >&2
  exit 1
fi
if ! node "$ROOT/tools/patch-embind-string.js" --check "$embind_source"; then
  echo "::error::The selected Tizen build image does not contain the required Embind std::string heap-safety patch." >&2
  echo "::error::No build was started. Rebuild and republish moonlight-tizen-build-env:6.1-v5, then retry." >&2
  exit 1
fi

if [[ "$DEBUG_MODE" != "true" && "$DEBUG_MODE" != "false" ]]; then
  echo "DEBUG_MODE must be true or false." >&2
  exit 1
fi
if [[ "$FORCE_GAME_MODE" != "true" && "$FORCE_GAME_MODE" != "false" ]]; then
  echo "FORCE_GAME_MODE must be true or false." >&2
  exit 1
fi
if [[ "$LOG_SHOW_PRIVATE_DATA" != "true" && "$LOG_SHOW_PRIVATE_DATA" != "false" ]]; then
  echo "LOG_SHOW_PRIVATE_DATA must be true or false." >&2
  exit 1
fi
mkdir -p "$HOME"
export EM_CONFIG="${EM_CONFIG:-$HOME/.emscripten}"

if [[ ! -s "$EM_CONFIG" ]]; then
  test -x "$EMSDK/emsdk"
  echo "Emscripten config is missing at $EM_CONFIG; regenerating it from the preinstalled latest-fastcomp SDK."
  EMSDK_BASH=1 "$EMSDK/emsdk" activate latest-fastcomp
fi

if [[ -f "$EMSDK/emsdk_env.sh" ]]; then
  source "$EMSDK/emsdk_env.sh"
else
  test -x "$EMSDK/emsdk"
  eval "$(EMSDK_BASH=1 "$EMSDK/emsdk" construct_env)"
fi

export EM_CACHE="${EM_CACHE:-$HOME/.emscripten_cache}"
mkdir -p "$EM_CACHE"

command -v emcc >/dev/null
command -v cmake >/dev/null
command -v ninja >/dev/null
index_js="$ROOT/wasm/platform/index.js"
service_js="$ROOT/res/service/service.js"
index_backup="$(mktemp)"
service_backup="$(mktemp)"
cp "$index_js" "$index_backup"
cp "$service_js" "$service_backup"
restore_sources() {
  cp "$index_backup" "$index_js"
  cp "$service_backup" "$service_js"
  rm -f "$index_backup" "$service_backup"
}
trap restore_sources EXIT
sed -i "s/__BUILD_TYPE__/$BUILD_TYPE/g" "$index_js"
sed -i "s/var DEBUG_MODE = false;/var DEBUG_MODE = $DEBUG_MODE;/" "$index_js"
sed -i "s/var SERVICE_DEBUG_MODE = false;/var SERVICE_DEBUG_MODE = $DEBUG_MODE;/" "$service_js"
sed -i "s/var LOG_SHOW_PRIVATE_DATA = false;/var LOG_SHOW_PRIVATE_DATA = (DEBUG_MODE \\&\\& $LOG_SHOW_PRIVATE_DATA);/" "$index_js"
sed -i "s/__OFFICIAL_RELEASE__/$OFFICIAL_RELEASE/g" "$index_js"
if [[ -n "$REPO_OWNER" ]]; then sed -i "s/__REPO_OWNER__/$REPO_OWNER/g" "$index_js"; fi
if [[ -n "$REPO_NAME" ]]; then sed -i "s/__REPO_NAME__/$REPO_NAME/g" "$index_js"; fi
if [[ "$OFFICIAL_RELEASE" != "true" ]]; then
  short_sha="$(git -C "$ROOT" rev-parse --short HEAD)"
  if [[ -n "$short_sha" ]]; then sed -i "s/__BUILD_COMMIT__/$short_sha/g" "$index_js"; fi
fi
node --check "$index_js"
FFMPEG_ROOT="${FFMPEG_ROOT:-$ROOT/ffmpeg-install}"
FFMPEG_WORK_DIR="${FFMPEG_WORK_DIR:-$ROOT/ffmpeg-build}"
export FFMPEG_ROOT FFMPEG_WORK_DIR
bash "$ROOT/scripts/build-ffmpeg.sh"
build_dir="$ROOT/build-moonlight-web"
rm -rf "$build_dir" "$OUT/web"
mkdir -p "$OUT"
cmake -DCMAKE_TOOLCHAIN_FILE="$EMSDK/fastcomp/emscripten/cmake/Modules/Platform/Emscripten.cmake" \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DMOONLIGHT_DEBUG_MODE="$DEBUG_MODE" \
  -DFFMPEG_ROOT="$FFMPEG_ROOT" -G Ninja -S "$ROOT" -B "$build_dir"
cmake --build "$build_dir" --parallel
cmake --install "$build_dir" --prefix "$build_dir"
widget="$build_dir/widget"
test -s "$widget/config.xml"
test -s "$widget/index.html"
test -s "$widget/moonlight-wasm.js"
test -s "$widget/moonlight-wasm.wasm"
test -s "$widget/service/service.js"
cp "$ROOT/res/icon.png" "$widget/"
if [[ "$FORCE_GAME_MODE" == "true" ]]; then
  sed -i 's|<tizen:metadata key="http://samsung.com/tv/metadata/use.voiceguide"|<tizen:metadata key="http://samsung.com/tv/metadata/use.game.mode" value="true"/>\n    <tizen:metadata key="http://samsung.com/tv/metadata/use.voiceguide"|' "$widget/config.xml"
  grep -q 'use.game.mode' "$widget/config.xml"
else
  if grep -q 'use.game.mode' "$widget/config.xml"; then
    echo "Unexpected Game Mode metadata in standard WGT." >&2
    exit 1
  fi
fi
cp -a "$widget" "$OUT/web"
if [[ "$DEBUG_MODE" == "true" ]]; then
  bash "$ROOT/tools/minify-web-js.sh" "$OUT/web" debug
  bash "$ROOT/tools/minify-web-css.sh" "$OUT/web" debug
else
  bash "$ROOT/tools/minify-web-js.sh" "$OUT/web" release
  bash "$ROOT/tools/minify-web-css.sh" "$OUT/web" release
fi
for file in config.xml index.html moonlight-wasm.js moonlight-wasm.wasm service/service.js; do
  test -s "$OUT/web/$file"
done
node --check "$OUT/web/platform.js"
node --check "$OUT/web/service/service.js"
echo "Moonlight Web payload built."
