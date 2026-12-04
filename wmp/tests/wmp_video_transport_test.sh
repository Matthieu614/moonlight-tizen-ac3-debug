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
  "$ROOT/wmp/tests/wmp_frame_pacer_test_support.c"
  "$ROOT/wmp/engine/mlclient/esplus_player.c"
)

build_and_run() {
  local name="$1"
  shift
  echo "::group::Build native video transport test with real ESPlus frame pacer ($name)"
  "$CC" "${COMMON[@]}" "$@" "${SOURCES[@]}" \
    -Wl,--gc-sections -Wl,--no-undefined -Wl,--wrap=clock_gettime -ldl -o "$TMP/wmp-video-transport-test"
  echo "::endgroup::"
  "$TMP/wmp-video-transport-test" seek-accepted
  "$TMP/wmp-video-transport-test" seek-rejected
  "$TMP/wmp-video-transport-test" stop
  "$TMP/wmp-video-transport-test" stale-idr
  "$TMP/wmp-video-transport-test" preroll-gate
  "$TMP/wmp-video-transport-test" preroll-timeout
  "$TMP/wmp-video-transport-test" audio-registration-timeout
  "$TMP/wmp-video-transport-test" prepare-timeout
  "$TMP/wmp-video-transport-test" prepare-callbacks-complete
  "$TMP/wmp-video-transport-test" prepare-missing-video-ready
  "$TMP/wmp-video-transport-test" prepare-missing-done
  "$TMP/wmp-video-transport-test" watchdog-stale-player
  "$TMP/wmp-video-transport-test" watchdog-stale-transport
  "$TMP/wmp-video-transport-test" watchdog-close-submit
  "$TMP/wmp-video-transport-test" watchdog-prepare-inflight
  "$TMP/wmp-video-transport-test" pacing-init-fallback
  "$TMP/wmp-video-transport-test" pacing-runtime-fallback
  "$TMP/wmp-video-transport-test" pacing-cancel
  "$TMP/wmp-video-transport-test" pacing-waits-for-playback-ready
  "$TMP/wmp-video-transport-test" seek-baseline
  "$TMP/wmp-video-transport-test" rebuild-stop-baseline
  "$TMP/wmp-video-transport-test" pacing-retry-once
  "$TMP/wmp-video-transport-test" cancelled-idr-cleanup
  "$TMP/wmp-video-transport-test" burst-pool-recovery
}

build_and_run normal
build_and_run address-sanitizer -fsanitize=address -fno-omit-frame-pointer
build_and_run undefined-behavior-sanitizer -fsanitize=undefined -fno-omit-frame-pointer
build_and_run thread-sanitizer -fsanitize=thread -fno-omit-frame-pointer
