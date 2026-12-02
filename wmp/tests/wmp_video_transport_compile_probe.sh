#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

CC="${CC:-cc}"
CFLAGS=(
  -std=c11
  -Wall
  -Wextra
  -Werror
  -pthread
  -DWMP_ESPLUS_TRANSPORT_TEST
  -ffunction-sections
  -fdata-sections
  -I"$ROOT/moonlight-common-c/src"
  -I"$ROOT/wmp/engine/mlclient"
  -I"$ROOT/wmp/service/src"
  -I"$ROOT/opus/include"
)

echo "::group::Compile production video_esplus.c with native host compiler"
"$CC" "${CFLAGS[@]}" -c "$ROOT/wmp/engine/mlclient/video_esplus.c" -o "$TMP/video_esplus.o"
echo "Compiling ESPlus player implementation (including monotonic frame pacer)"
"$CC" "${CFLAGS[@]}" -c "$ROOT/wmp/engine/mlclient/esplus_player.c" -o "$TMP/esplus_player.o"
echo "::endgroup::"

echo "::group::Undefined symbols in production object"
nm -u "$TMP/video_esplus.o" | tee "$TMP/undefined-symbols.txt"
echo "::endgroup::"

echo "Native compile probe passed. Link-time dependencies are listed above."
