#!/bin/sh
# launch.sh -- EmulationStation / ROCKNIX launcher template for the
# 《侠客风云传》 port. Place next to the loader binary in the game dir.
#
# The frontend runs this script with the game's directory as cwd (or $1).
# It only touches files INSIDE the game dir. If data.sqsh (or data-aot.sqsh)
# is present, it mounts the SquashFS image read-only over assets/bin/Data
# inside a private mount namespace (unshare -m --propagation private) so
# nothing leaks on exit; otherwise it falls back to loose assets/.
set -u
GAMEDIR="${1:-$(dirname "$0")}"
cd "$GAMEDIR" || exit 1

export HOME=${HOME:-/storage}
export SDL_AUDIODRIVER=${SDL_AUDIODRIVER:-pulseaudio}
# Drive the UnityPlayer JNI lifecycle directly (bypasses the NativeActivity
# glue thread); game.ini carries everything else.
export U4_SKIP_ONCREATE=1

SQSH=""
if [ -f "./data.sqsh" ]; then
  SQSH="./data.sqsh"
elif [ -f "./data-aot.sqsh" ]; then
  SQSH="./data-aot.sqsh"
fi

# Exit paths: SELECT+START (hold SELECT >=80ms + START, or hold both >=280ms)
# is handled by the gamepad core; L/R + ESC by the loader main loop;
# ESC+ENTER by the SDL layer.
if [ -n "$SQSH" ] && command -v unshare >/dev/null 2>&1; then
  mkdir -p ./assets/bin/Data
  exec unshare -m --propagation private sh -c '
    set -eu
    mount -t squashfs -o ro,loop "$1" ./assets/bin/Data
    if [ -f "./maptalk-fast.so" ] && [ -f "./assets/bin/Data/Managed/Assembly-CSharp.dll.so" ]; then
      mount --bind ./maptalk-fast.so ./assets/bin/Data/Managed/Assembly-CSharp.dll.so
    fi
    exec ./xkfyz_loader . 2> ./u4exec.txt
  ' _ "$SQSH"
fi

exec ./xkfyz_loader . 2> ./u4exec.txt
