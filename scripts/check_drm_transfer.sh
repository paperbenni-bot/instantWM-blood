#!/usr/bin/env bash
# No seat or physical graphics devices needed.
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${BLOOD_CC:-clang-19}" -O1 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    $(pkg-config --cflags libdrm pixman-1 freetype2) scripts/drm_transfer_test.c \
    -ldrm -lgbm -lEGL -lseat -lm -o "$tmp/transfer"
"$tmp/transfer"
