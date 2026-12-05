#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"
COMMON=(
  -std=gnu11
  -D_POSIX_C_SOURCE=200809L
  -Wall -Wextra -Werror
  -Wno-unused-function
  -ffunction-sections -fdata-sections
  -pthread
  -I"$ROOT/moonlight-common-c/src"
  -I"$ROOT/wmp/engine/mlclient"
  -I"$ROOT/wmp/service/src"
  -I"$ROOT/libgamestream"
  -I"$ROOT/opus/include"
  -I"$ROOT/opus/src"
  -I"$ROOT/opus/silk"
  -I"$ROOT/opus/celt"
  -I"$ROOT/opus/silk/fixed"
)
SOURCE="$ROOT/wmp/tests/wmp_nudge_test.c"

build_and_run() {
  local name="$1"
  shift
  echo "::group::Build native NUDGE tests ($name)"
  "$CC" "${COMMON[@]}" "$@" "$SOURCE" \
    -Wl,--gc-sections -Wl,--wrap=clock_gettime -ldl \
    -o "$TMP/wmp-nudge-test"
  echo "::endgroup::"
  "$TMP/wmp-nudge-test"
}

build_and_run normal
build_and_run address-sanitizer -fsanitize=address -fno-omit-frame-pointer
build_and_run undefined-behavior-sanitizer -fsanitize=undefined -fno-omit-frame-pointer
