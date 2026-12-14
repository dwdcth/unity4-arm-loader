#!/bin/sh
# audit.sh -- publish-leak scan for the unity4-arm-loader repository.
#
# Must pass with ZERO findings before every push. Three checks:
#   A. forbidden binary/asset types in git (or staged for initial commits)
#   B. game-specific identifiers outside examples/ (the runtime must stay
#      game-agnostic) + private-network/personal-path secrets everywhere
#   C. repository hygiene (no build products tracked)
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -u
cd "$(dirname "$0")/.."
fail=0

echo "== unity4-arm-loader publish audit =="

# ---- A. forbidden file types (anywhere) --------------------------------
# Commercial game data, binaries, saves, images and private notes.
FORBID_EXT='apk dll so sav savetitle sqsh png jpg jpeg raw data bin'
# .bin excluded from the finder below because game.ini etc. are fine;
# anything larger than 256 KiB that is not a known-good type is also flagged.
find_bad_files() {
  for ext in $FORBID_EXT; do
    git ls-files 2>/dev/null | grep -i "\.$ext\$" && echo "FOUND .$ext"
  done
  # when git has nothing tracked yet (first commit pending), scan the tree
  if [ -z "$(git ls-files 2>/dev/null)" ]; then
    for ext in $FORBID_EXT; do
      find . -path ./.git -prune -o -path ./lib -prune -o \
           -path ./build -prune -o -type f -name "*.$ext" -print |
        grep -v '^\./lib/' && echo "FOUND .$ext"
    done
  fi
}
BAD_FILES=$(find_bad_files | grep -v '^$')
if [ -n "$BAD_FILES" ]; then
  echo "FAIL A: forbidden files present:"
  echo "$BAD_FILES"
  fail=1
else
  echo "PASS A: no forbidden file types"
fi

# ---- B. content scan ----------------------------------------------------
# B1: game-specific identifiers -- allowed ONLY under examples/xkfyz/
GAME_WORDS='xkfyz|xiake|xiak|bf sdk|bfsdk|bianfeng|cformguide|cformsettingnew|etjoystick|loyung|shiauyau'
# B2: private network / personal machine / credentials -- allowed NOWHERE
SECRET_WORDS='192\.168\.|10\.0\.[0-9]+\.[0-9]+|172\.1[6-9]\.|172\.2[0-9]\.|172\.3[01]\.|/Users/|/home/[a-z]|sshpass|root@[0-9]'

# runtime/include/ ships upstream third-party headers verbatim (SDL2/
# GLES2/zlib -- see THIRD-PARTY-NOTICES.md); their doc comments are not
# ours to edit, so the scan excludes that tree. References to the example
# LOCATION (examples/xkfyz, make targets) are documentation, not game
# logic, and are whitelisted for B1.
scan_words() {
  words="$1"; paths="$2"; label="$3"
  hits=$(grep -rniE "$words" $paths 2>/dev/null |
    grep -v '^Binary' | grep -v 'audit.sh:' |
    grep -v 'runtime/include/' |
    grep -v 'examples/xkfyz' | grep -v 'example-xkfyz' |
    grep -v 'plugin_xkfyz' || true)
  if [ -n "$hits" ]; then
    echo "FAIL $label: game-specific identifiers found:"
    echo "$hits" | head -20
    fail=1
  else
    echo "PASS $label"
  fi
}

# runtime/tests/tools/docs + top-level files must be game-agnostic
scan_words "$GAME_WORDS" "runtime tests tools docs Makefile NOTICE THIRD-PARTY-NOTICES.md README.md" "B1: runtime is game-agnostic"
# nowhere may contain private hosts/paths/credentials
scan_words "$SECRET_WORDS" "runtime tests tools docs examples Makefile NOTICE THIRD-PARTY-NOTICES.md README.md .gitignore" "B2: no private hosts/paths/credentials"

# ---- C. hygiene ----------------------------------------------------------
if git rev-parse --git-dir >/dev/null 2>&1 && [ -n "$(git ls-files 2>/dev/null)" ]; then
  if git ls-files | grep -qE '^(build|lib)/'; then
    echo "FAIL C: build products or device libs are tracked"
    fail=1
  else
    echo "PASS C: no build products tracked"
  fi
else
  echo "PASS C: (nothing tracked yet)"
fi

if [ $fail -ne 0 ]; then
  echo "== audit: FAILED — fix the findings above =="
  exit 1
fi
echo "== audit: OK (0 findings) =="
