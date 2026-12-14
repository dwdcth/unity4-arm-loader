#!/bin/sh
# pack_from_apk.sh -- One-command APK -> SquashFS packager for the
# 《侠客风云传》(Tale of Wuxia) handheld port.
#
# Usage:
#   ./examples/xkfyz/pack_from_apk.sh <original.apk> <output_dir>
#
# Produces a self-contained, ready-to-copy game directory using a single
# LZ4-compressed SquashFS image (data.sqsh) instead of ~16,500 loose files,
# while keeping saves/config writable outside the image and preserving the
# original APK untouched.
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

usage() {
  echo "Usage: $0 <original.apk> <output_dir>" >&2
  exit 2
}

[ $# -eq 2 ] || usage

APK_IN="$1"
OUT_DIR="$2"

[ -f "$APK_IN" ] || { echo "error: APK not found: $APK_IN" >&2; exit 1; }

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
LOADER_BIN="$REPO_ROOT/build/xkfyz_loader"
MT_TOOL="$REPO_ROOT/tools/enable_threaded_rendering.py"

for tool in python3 unzip mksquashfs; do
  command -v "$tool" >/dev/null 2>&1 || {
    echo "error: required tool not found in PATH: $tool" >&2
    exit 1
  }
done

[ -f "$MT_TOOL" ] || { echo "error: missing helper: $MT_TOOL" >&2; exit 1; }

if [ ! -x "$LOADER_BIN" ]; then
  echo "==> build/xkfyz_loader not found; building via make example-xkfyz..."
  make -C "$REPO_ROOT" example-xkfyz
fi

mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"
APK_IN="$(cd "$(dirname "$APK_IN")" && pwd)/$(basename "$APK_IN")"

if [ -e "$OUT_DIR/game_core.apk" ]; then
  echo "error: $OUT_DIR/game_core.apk already exists; choose a fresh output_dir" >&2
  exit 1
fi

STAGING="$(mktemp -d "${TMPDIR:-/tmp}/xkfyz-pack.XXXXXX")"
trap 'rm -rf "$STAGING"' EXIT INT TERM

echo "==> [1/5] Generating MT-enabled game_core.apk (original APK preserved)..."
python3 "$MT_TOOL" "$APK_IN" "$OUT_DIR/game_core.apk"

echo "==> [2/5] Extracting ARM32 engine libraries (libunity/libmono/libmain)..."
unzip -oq "$APK_IN" \
  lib/armeabi-v7a/libunity.so \
  lib/armeabi-v7a/libmono.so \
  lib/armeabi-v7a/libmain.so \
  -d "$OUT_DIR"

echo "==> [3/5] Staging assets/bin/Data/ with MT-enabled mainData..."
unzip -oq "$APK_IN" 'assets/bin/Data/*' -d "$STAGING"
unzip -oq "$OUT_DIR/game_core.apk" 'assets/bin/Data/mainData' -d "$STAGING"

DATA_COUNT="$(find "$STAGING/assets/bin/Data" -type f | wc -l | tr -d ' ')"
echo "==> [4/5] Packing $DATA_COUNT data files into data.sqsh (LZ4, 128 KiB blocks)..."
mksquashfs "$STAGING/assets/bin/Data" "$OUT_DIR/data.sqsh" \
  -comp lz4 -b 131072 -no-xattrs -noappend -no-progress >/dev/null

echo "==> [5/5] Creating mountpoint, writable Config, and runtime files..."
mkdir -p "$OUT_DIR/assets/bin/Data"
if unzip -l "$APK_IN" 'assets/Config/*' >/dev/null 2>&1; then
  unzip -oq "$APK_IN" 'assets/Config/*' -d "$OUT_DIR"
fi

cp "$LOADER_BIN" "$OUT_DIR/xkfyz_loader"
cp "$SCRIPT_DIR/game.ini" "$OUT_DIR/game.ini"
cp "$SCRIPT_DIR/launch.sh" "$OUT_DIR/launch.sh"
chmod +x "$OUT_DIR/xkfyz_loader" "$OUT_DIR/launch.sh"

echo ""
echo "== Package ready: $OUT_DIR =="
du -sh "$OUT_DIR" "$OUT_DIR/data.sqsh" "$OUT_DIR/game_core.apk" \
  "$OUT_DIR/lib/armeabi-v7a" "$OUT_DIR/xkfyz_loader" 2>/dev/null || true
echo ""
echo "Contents:"
ls -lh "$OUT_DIR"
echo "Copy $OUT_DIR to your handheld (e.g. /storage/roms/ports/xkfyz/) and run ./launch.sh"
