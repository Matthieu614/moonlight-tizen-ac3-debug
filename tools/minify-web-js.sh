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
command -v sha256sum >/dev/null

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
# Terser CLI prints a label before the numeric version (for example,
# "terser 5.39.0"); compare the final token to the pinned version.
resolved_version="${resolved_version##* }"
if [[ "$resolved_version" != "$TERSER_VERSION" ]]; then
  echo "Unexpected Terser version: $resolved_version (expected $TERSER_VERSION)." >&2
  exit 1
fi

manifest_dir="$(mktemp -d)"
trap 'rm -rf "$manifest_dir"; find "$WEB_ROOT" -type f -name "*.terser-tmp" -delete' EXIT
find "$WEB_ROOT" -type f -name '*.js' -printf '%P\n' | LC_ALL=C sort > "$manifest_dir/js-before.txt"
if [[ ! -s "$manifest_dir/js-before.txt" ]]; then
  echo "No JavaScript files found in web payload." >&2
  exit 1
fi

# These files are deliberately excluded from rewriting; verify their bytes
# remain identical after minification.
: > "$manifest_dir/protected-before.txt"
while IFS= read -r -d '' js_file; do
  case "$js_file" in
    "$WEB_ROOT/moonlight-wasm.js"|*.min.js)
      sha256sum "$js_file" >> "$manifest_dir/protected-before.txt"
      ;;
  esac
done < <(find "$WEB_ROOT" -type f -name '*.js' -print0)

minified_count=0
excluded_count=0
original_bytes=0
minified_bytes=0

while IFS= read -r -d '' js_file; do
  # The Emscripten glue has its own build/patch pipeline. Vendor files named
  # *.min.js are already minified and must never be minified a second time.
  case "$js_file" in
    "$WEB_ROOT/moonlight-wasm.js"|*.min.js)
      excluded_count=$((excluded_count + 1))
      continue
      ;;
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

# Integrity checks: file inventory must be unchanged, every JS file must parse,
# and all explicitly excluded files must retain their original SHA-256.
find "$WEB_ROOT" -type f -name '*.js' -printf '%P\n' | LC_ALL=C sort > "$manifest_dir/js-after.txt"
if ! cmp -s "$manifest_dir/js-before.txt" "$manifest_dir/js-after.txt"; then
  echo "JavaScript file inventory changed during minification." >&2
  exit 1
fi

while IFS= read -r -d '' js_file; do
  test -s "$js_file"
  node --check "$js_file"
done < <(find "$WEB_ROOT" -type f -name '*.js' -print0)

: > "$manifest_dir/protected-after.txt"
while IFS= read -r -d '' js_file; do
  case "$js_file" in
    "$WEB_ROOT/moonlight-wasm.js"|*.min.js)
      sha256sum "$js_file" >> "$manifest_dir/protected-after.txt"
      ;;
  esac
done < <(find "$WEB_ROOT" -type f -name '*.js' -print0)

if ! cmp -s "$manifest_dir/protected-before.txt" "$manifest_dir/protected-after.txt"; then
  echo "An excluded JavaScript file was modified during minification." >&2
  exit 1
fi

if find "$WEB_ROOT" -type f -name '*.terser-tmp' -print -quit | grep -q .; then
  echo "Temporary Terser output was left in the web payload." >&2
  exit 1
fi

echo "Integrity checks passed: $minified_count minified, $excluded_count excluded, all JavaScript files parse, excluded files unchanged."

if (( minified_bytes >= original_bytes )); then
  echo "Warning: minified JavaScript is not smaller overall ($original_bytes -> $minified_bytes bytes)." >&2
else
  saved_bytes=$((original_bytes - minified_bytes))
  saved_percent=$((saved_bytes * 100 / original_bytes))
  echo "Minified JavaScript: $original_bytes -> $minified_bytes bytes (${saved_percent}% smaller)."
fi
