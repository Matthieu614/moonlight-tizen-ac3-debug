#!/usr/bin/env bash
set -euo pipefail

WEB_ROOT="${1:?Usage: minify-web-js.sh <web-root> [release|debug]}"
MODE="${2:-release}"

if [[ ! -d "$WEB_ROOT" ]]; then
  echo "Web payload directory does not exist: $WEB_ROOT" >&2
  exit 1
fi
if [[ "$MODE" != "release" && "$MODE" != "debug" ]]; then
  echo "Mode must be release or debug." >&2
  exit 1
fi

if [[ "$MODE" == "debug" ]]; then
  echo "Debug build: preserving readable JavaScript sources."
  exit 0
fi

command -v node >/dev/null
command -v npm >/dev/null

# The Emscripten environment prepends its bundled Node 12 to PATH. Run npm
# with the build image's Node 24 explicitly first, while keeping the bundled
# Node available for the compatibility syntax checks below.
if [[ -x /usr/bin/node && -x /usr/bin/npm ]]; then
  NPM_CMD=(env "PATH=/usr/bin:/bin:$PATH" /usr/bin/npm)
else
  NPM_CMD=(npm)
fi

# Pin the minifier version so CI and local builds use the same transformation.
TERSER_VERSION="5.39.0"
resolved_version="$("${NPM_CMD[@]}" exec --yes --package="terser@${TERSER_VERSION}" -- terser --version)"
if [[ "$resolved_version" != "$TERSER_VERSION" ]]; then
  echo "Unexpected Terser version: $resolved_version (expected $TERSER_VERSION)." >&2
  exit 1
fi

minified_count=0
original_bytes=0
minified_bytes=0

while IFS= read -r -d '' js_file; do
  # Emscripten's generated glue has its own build/patch pipeline. Third-party
  # files already shipped minified are left untouched to avoid reprocessing.
  case "$js_file" in
    "$WEB_ROOT/moonlight-wasm.js"|*.min.js) continue ;;
  esac

  tmp_file="${js_file}.terser-tmp"
  rm -f "$tmp_file"

  "${NPM_CMD[@]}" exec --yes --package="terser@${TERSER_VERSION}" -- terser "$js_file" \
    --compress \
    --mangle \
    --keep-fnames \
    --keep-classnames \
    --output "$tmp_file"

  test -s "$tmp_file"
  node --check "$tmp_file"
  original_bytes=$((original_bytes + $(wc -c < "$js_file")))
  minified_bytes=$((minified_bytes + $(wc -c < "$tmp_file")))
  mv "$tmp_file" "$js_file"
  minified_count=$((minified_count + 1))
done < <(find "$WEB_ROOT" -type f -name '*.js' -print0)

if (( minified_count == 0 )); then
  echo "No JavaScript files were selected for minification." >&2
  exit 1
fi

if (( minified_bytes >= original_bytes )); then
  echo "Warning: minified JavaScript is not smaller overall ($original_bytes -> $minified_bytes bytes)." >&2
else
  saved_bytes=$((original_bytes - minified_bytes))
  saved_percent=$((saved_bytes * 100 / original_bytes))
  echo "Minified $minified_count JavaScript files: $original_bytes -> $minified_bytes bytes (${saved_percent}% smaller)."
fi
