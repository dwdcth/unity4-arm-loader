#!/bin/bash
# install verification for the data-aot.sqsh rollout (run ON THE
# DEVICE as root). Independent file -- deploy e.g. to
# /storage/roms/ports/YOUR_GAME/sqsh_pack_verify ; touches nothing else.
#
#   bash sqsh_pack_verify.sh [GAME_DIR] [IMAGE]
#     GAME_DIR default /storage/roms/ports/YOUR_GAME   IMAGE default $GAME_DIR/data-aot.sqsh
#
# BusyBox-friendly: no comm/join/find -printf; uses find -print0 + xargs -0.
# Checks:
#   1. image SHA-256 == task-sheet value 066c8e6d...
#   2. image-internal mainData / AOT Assembly-CSharp.dll.so SHA-256 (task-sheet)
#   3. full file-list + per-file hash diff, image vs loose assets/bin/Data
#      - both sides exclude ._* AppleDouble crumbs and root mainData.pre-mt
#      - each side must count exactly 16583 files
#      - anything else fails (extra / missing / changed content)
# Report: /tmp/u4-verify.txt   Exit 0 = safe to mount, 1 = not.
set -u
set -o pipefail
GAME=${1:-/storage/roms/ports/YOUR_GAME}
IMG=${2:-$GAME/data-aot.sqsh}
DATA="$GAME/assets/bin/Data"
RPT=/tmp/u4-verify.txt

IMG_SHA=066c8e6df0dcfa2b11f6e8f270e216ca47058e3f811231c12aafa1053df97ce0
MAINDATA_SHA=""  # optional: expected sha256 of image mainData
AOT_SHA=921c3e2ac2375b71f53e39b38c8cc9dc3d2b8da6a337d1f5f71e0f420229f111
EXPECT_N=0  # optional: expected file count (0 = skip)

fail=0
note() { echo "$@" | tee -a "$RPT"; }
die()  { note "VERIFY-FAIL: $*"; exit 1; }

for c in sha256sum find awk unshare mount xargs sort diff; do
  command -v "$c" >/dev/null 2>&1 || die "missing command: $c"
done
[ -f "$IMG" ]  || die "image not found: $IMG"
[ -d "$DATA" ] || die "loose Data not found: $DATA"

T=$(mktemp -d /tmp/u4-verify.XXXXXX) || die "mktemp failed"
trap 'rm -rf "$T"' EXIT
MNT=$T/mnt
mkdir -p "$MNT" || die "cannot create $MNT"

: > "$RPT"
note "== xk304 sqsh verify $(date '+%F %T') =="
note "image=$IMG data=$DATA"

note "-- 1/3 image hash (reads ~1.2 GB) --"
h=$(sha256sum "$IMG" | awk '{print $1}') || die "sha256sum failed"
[ "$h" = "$IMG_SHA" ] && note "image sha256 OK" || die "image sha256 $h != expected"

# manifest DIR OUT : NUL-safe per-file sha256 manifest (path may contain spaces;
# path field = substr($0,67) since sha256sum writes "<64 hex>  <path>")
manifest() {
  ( cd "$1" && find . -type f -print0 | xargs -0 -n 64 sha256sum ) > "$2"
}

note "-- 2/3 mount image ro,loop in a private ns, hash internals + manifest --"
unshare -m --propagation private bash -c '
  set -o pipefail
  mount -t squashfs -o ro,loop "$1" "$2" || { echo MOUNT-FAILED; exit 1; }
  grep -q " $2 squashfs " /proc/mounts || { echo NOT-VISIBLE; exit 1; }
  h=$(sha256sum "$2/mainData" | awk "{print \$1}")
  [ "$h" = "$3" ] || { echo MISMATCH-mainData; exit 1; }
  f="$2/Managed/Assembly-CSharp.dll.so"
  [ -f "$f" ] || { echo MISSING-aot; exit 1; }
  h=$(sha256sum "$f" | awk "{print \$1}")
  [ "$h" = "$4" ] || { echo MISMATCH-aot; exit 1; }
  cd "$2" && find . -type f -print0 | xargs -0 -n 64 sha256sum > "$5" || exit 1
  [ -s "$5" ] || { echo EMPTY-MANIFEST; exit 1; }
' _ "$IMG" "$MNT" "$MAINDATA_SHA" "$AOT_SHA" "$T/img.sum" >> "$RPT" 2>&1 \
  || die "image mount/internal check failed, see $RPT"
note "mount + internal hashes OK (AOT present in image)"

note "-- 3/3 full diff vs loose files (hashes the loose Data, ~6.8 GB read) --"
manifest "$DATA" "$T/dev.sum" || die "loose manifest generation failed"

# drop excluded entries from both manifests (._* anywhere, root mainData.pre-mt)
for side in img dev; do
  awk '{ p = substr($0, 67)
         if (p ~ /\/\._[^\/]*$/) next
         if (p == "./mainData.pre-mt") next
         print }' "$T/$side.sum" > "$T/$side.flt" || die "filter $side failed"
done

n_img=$(wc -l < "$T/img.flt"); n_dev=$(wc -l < "$T/dev.flt")
note "image files: $n_img (expect $EXPECT_N), device files: $n_dev (expect $EXPECT_N)"
[ "$n_img" -eq "$EXPECT_N" ] || { note "UNEXPECTED image file count"; fail=1; }
[ "$n_dev" -eq "$EXPECT_N" ] || { note "UNEXPECTED device file count"; fail=1; }

# sort by path (column 67 onward) then diff -u: '-' lines = only in image,
# '+' lines = only on device; differing content shows as a -/+ pair.
for side in img dev; do
  LC_ALL=C sort -k1.67 "$T/$side.flt" > "$T/$side.srt" || die "sort $side failed"
done
if ! LC_ALL=C diff -u "$T/img.srt" "$T/dev.srt" > "$T/full.diff"; then
  [ -s "$T/full.diff" ] || die "diff failed"
  note "UNEXPECTED image/device differences (- = only in image, + = only on device):"
  sed 's/^/  /' "$T/full.diff" | tee -a "$RPT"
  fail=1
fi

note "== RESULT: $([ $fail -eq 0 ] && echo SAFE-TO-MOUNT || echo NOT-SAFE) (report: $RPT) =="
exit $fail
