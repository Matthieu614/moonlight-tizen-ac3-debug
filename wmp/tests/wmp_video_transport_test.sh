#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"
COMMON=(
  -std=c11 -Wall -Wextra -Werror -pthread
  -D_POSIX_C_SOURCE=200809L
  -DWMP_ESPLUS_TRANSPORT_TEST
  -DWMP_ESPLUS_PACING_HARNESS
  -ffunction-sections -fdata-sections
  -I"$ROOT/moonlight-common-c/src"
  -I"$ROOT/wmp/engine/mlclient"
  -I"$ROOT/wmp/service/src"
  -I"$ROOT/opus/include"
)
SOURCES=(
  "$ROOT/wmp/tests/wmp_video_transport_test.c"
  "$ROOT/wmp/tests/wmp_video_transport_mocks.c"
  "$ROOT/wmp/engine/mlclient/esplus_player.c"
)

build_and_run() {
  local name="$1"
  shift
  echo "::group::Build native video transport test with real ESPlus frame pacer ($name)"
  "$CC" "${COMMON[@]}" "$@" "${SOURCES[@]}" \
    -Wl,--gc-sections -Wl,--no-undefined -ldl -o "$TMP/wmp-video-transport-test"
  echo "::endgroup::"
  "$TMP/wmp-video-transport-test" seek-accepted
  "$TMP/wmp-video-transport-test" seek-rejected
  "$TMP/wmp-video-transport-test" stop
  "$TMP/wmp-video-transport-test" stale-idr
  "$TMP/wmp-video-transport-test" pacing-cancel
  "$TMP/wmp-video-transport-test" seek-baseline
  "$TMP/wmp-video-transport-test" rebuild-stop-baseline
  "$TMP/wmp-video-transport-test" pacing-retry-once
}

build_and_run normal
build_and_run address-sanitizer -fsanitize=address -fno-omit-frame-pointer
build_and_run undefined-behavior-sanitizer -fsanitize=undefined -fno-omit-frame-pointer
build_and_run thread-sanitizer -fsanitize=thread -fno-omit-frame-pointer
