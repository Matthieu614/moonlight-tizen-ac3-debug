#!/usr/bin/env bash
set -euo pipefail

WEB_ROOT="${1:?Usage: minify-web-css.sh <web-root> [release|debug]}"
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
  echo "Debug build: preserving readable CSS sources."
  exit 0
fi

command -v node >/dev/null
command -v npm >/dev/null
command -v sha256sum >/dev/null

# Match the pinned Node/npm selection used by the JavaScript minifier.
if [[ -x /usr/bin/node && -x /usr/bin/npm ]]; then
  NPM_CMD=(env "PATH=/usr/bin:/bin:$PATH" /usr/bin/npm)
else
  NPM_CMD=(npm)
fi

# Pin the CSS minifier so local and CI Release builds are reproducible.
CLEANCSS_VERSION="5.6.3"
resolved_version="$("${NPM_CMD[@]}" exec --yes --package="clean-css-cli@${CLEANCSS_VERSION}" -- cleancss --version)"
# clean-css-cli may prefix its numeric version with a package label.
resolved_version="${resolved_version##* }"
if [[ "$resolved_version" != "$CLEANCSS_VERSION" ]]; then
  echo "Unexpected clean-css-cli version: $resolved_version (expected $CLEANCSS_VERSION)." >&2
  exit 1
fi

manifest_dir="$(mktemp -d)"
trap 'rm -rf "$manifest_dir"; find "$WEB_ROOT" -type f -name "*.cleancss-tmp" -delete' EXIT
find "$WEB_ROOT" -type f -name '*.css' -printf '%P\n' | LC_ALL=C sort > "$manifest_dir/css-before.txt"
if [[ ! -s "$manifest_dir/css-before.txt" ]]; then
  echo "No CSS files found in web payload." >&2
  exit 1
fi

# Already-minified stylesheets are protected and must remain byte-identical.
: > "$manifest_dir/protected-before.txt"
while IFS= read -r -d '' css_file; do
  case "$css_file" in
    *.min.css) sha256sum "$css_file" >> "$manifest_dir/protected-before.txt" ;;
  esac
done < <(find "$WEB_ROOT" -type f -name '*.css' -print0)

minified_count=0
excluded_count=0
original_bytes=0
minified_bytes=0

while IFS= read -r -d '' css_file; do
  case "$css_file" in
    *.min.css)
      excluded_count=$((excluded_count + 1))
      continue
      ;;
  esac

  tmp_file="${css_file}.cleancss-tmp"
  rm -f "$tmp_file"

  "${NPM_CMD[@]}" exec --yes --package="clean-css-cli@${CLEANCSS_VERSION}" -- cleancss \
    --level 1 \
    --output "$tmp_file" \
    "$css_file"

  test -s "$tmp_file"
  original_bytes=$((original_bytes + $(wc -c < "$css_file")))
  minified_bytes=$((minified_bytes + $(wc -c < "$tmp_file")))
  mv "$tmp_file" "$css_file"
  minified_count=$((minified_count + 1))
done < <(find "$WEB_ROOT" -type f -name '*.css' -print0)

find "$WEB_ROOT" -type f -name '*.css' -printf '%P\n' | LC_ALL=C sort > "$manifest_dir/css-after.txt"
if ! cmp -s "$manifest_dir/css-before.txt" "$manifest_dir/css-after.txt"; then
  echo "CSS file inventory changed during minification." >&2
  exit 1
fi

# Re-run the pinned parser/minifier in validation mode for every resulting CSS
# file. This catches malformed output without rewriting the payload.
while IFS= read -r -d '' css_file; do
  test -s "$css_file"
  validation_file="${css_file}.cleancss-tmp"
  "${NPM_CMD[@]}" exec --yes --package="clean-css-cli@${CLEANCSS_VERSION}" -- cleancss \
    --level 1 \
    --output "$validation_file" \
    "$css_file"
  test -s "$validation_file"
  rm -f "$validation_file"
done < <(find "$WEB_ROOT" -type f -name '*.css' -print0)

: > "$manifest_dir/protected-after.txt"
while IFS= read -r -d '' css_file; do
  case "$css_file" in
    *.min.css) sha256sum "$css_file" >> "$manifest_dir/protected-after.txt" ;;
  esac
done < <(find "$WEB_ROOT" -type f -name '*.css' -print0)

if ! cmp -s "$manifest_dir/protected-before.txt" "$manifest_dir/protected-after.txt"; then
  echo "An excluded CSS file was modified during minification." >&2
  exit 1
fi

if find "$WEB_ROOT" -type f -name '*.cleancss-tmp' -print -quit | grep -q .; then
  echo "Temporary clean-css output was left in the web payload." >&2
  exit 1
fi

echo "Integrity checks passed: $minified_count minified, $excluded_count excluded, all CSS files parsed, excluded files unchanged."

if (( minified_count == 0 )); then
  echo "No CSS files needed minification; all CSS files were excluded."
elif (( minified_bytes >= original_bytes )); then
  echo "Warning: minified CSS is not smaller overall ($original_bytes -> $minified_bytes bytes)." >&2
else
  saved_bytes=$((original_bytes - minified_bytes))
  saved_percent=$((saved_bytes * 100 / original_bytes))
  echo "Minified CSS: $original_bytes -> $minified_bytes bytes (${saved_percent}% smaller)."
fi
