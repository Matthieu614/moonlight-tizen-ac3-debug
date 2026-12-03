#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"

"$CC" \
  -std=gnu11 \
  -D_POSIX_C_SOURCE=200809L \
  -Wall -Wextra -Werror -Wno-unused-function \
  -ffunction-sections -fdata-sections \
  -pthread \
  -I"$ROOT/moonlight-common-c/src" \
  -I"$ROOT/wmp/engine/mlclient" \
  -I"$ROOT/wmp/service/src" \
  -I"$ROOT/libgamestream" \
  -I"$ROOT/opus/include" \
  -I"$ROOT/opus/src" \
  -I"$ROOT/opus/silk" \
  -I"$ROOT/opus/celt" \
  -I"$ROOT/opus/silk/fixed" \
  "$ROOT/wmp/tests/audio_lifecycle_barrier_test.c" \
  -Wl,--gc-sections \
  -Wl,--wrap=pthread_mutex_lock \
  -Wl,--wrap=pthread_mutex_unlock \
  -Wl,--wrap=pthread_cond_wait \
  -ldl \
  -o "$TMP/audio-lifecycle-barrier-test"

"$TMP/audio-lifecycle-barrier-test"
