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

# Parse the whole argv before touching the filesystem: display flags and the
# game dir share one command line (frontends pass the dir as $1, humans pass
# --backend=... alongside or after it).
#
# Display backend selection (see [display] in game.ini):
#   --backend=<auto|dmabuf|kmsdrm|wayland|x11|sdl2>  forces the chain start
#   --strict-backend                                  disables the fallback
# Without these the game.ini [display] keys (or U4_VIDEO_BACKEND) rule.
# The game dir is the first argument not starting with "--"; later
# positionals and unknown flags are ignored.
GAMEDIR=""
BACKEND=""
STRICT=""
for a in "$@"; do
  case "$a" in
    --backend=*) BACKEND="${a#--backend=}" ;;
    --strict-backend) STRICT=1 ;;
    --*) ;; # reserved for future flags
    *) [ -n "$GAMEDIR" ] || GAMEDIR="$a" ;;
  esac
done
GAMEDIR="${GAMEDIR:-$(dirname "$0")}"
cd "$GAMEDIR" || exit 1
[ -n "$BACKEND" ] && export U4_VIDEO_BACKEND="$BACKEND"
[ -n "$STRICT" ] && export U4_VIDEO_STRICT=1

export HOME=${HOME:-/storage}
export SDL_AUDIODRIVER=${SDL_AUDIODRIVER:-pulseaudio}
# Drive the UnityPlayer JNI lifecycle directly (bypasses the NativeActivity
# glue thread); game.ini carries everything else.
export U4_SKIP_ONCREATE=${U4_SKIP_ONCREATE:-1}
# Optional save-data isolation (see [paths] in game.ini): export
# U4_SAVE_DIR=/storage/saves/xkfyz to redirect all game writes there
# instead of the game dir.

# Prefer data-aot.sqsh (includes precompiled AOT images) over data.sqsh.
SQSH=""
if [ -f "./data-aot.sqsh" ]; then
  SQSH="./data-aot.sqsh"
elif [ -f "./data.sqsh" ]; then
  SQSH="./data.sqsh"
fi

# Exit paths: SELECT+START (hold SELECT >=80ms + START, or hold both >=280ms)
# is handled by the gamepad core; L/R + ESC by the loader main loop;
# ESC+ENTER by the SDL layer.
if [ -n "$SQSH" ] && command -v unshare >/dev/null 2>&1; then
  mkdir -p ./assets/bin/Data
  exec unshare -m --propagation private sh -c '
    set -eu
    mount -t squashfs -o ro,loop "$1" ./assets/bin/Data
    echo "[sqsh] mounted $1 -> ./assets/bin/Data (ro,loop,private)" >&2
    if [ -f "./maptalk-fast.so" ] && [ -f "./assets/bin/Data/Managed/Assembly-CSharp.dll.so" ]; then
      mount --bind ./maptalk-fast.so ./assets/bin/Data/Managed/Assembly-CSharp.dll.so
      echo "[sqsh] bind-mounted ./maptalk-fast.so -> Assembly-CSharp.dll.so" >&2
    fi
    exec ./xkfyz_loader .
  ' _ "$SQSH" 2> ./u4exec.txt
fi

exec ./xkfyz_loader . 2> ./u4exec.txt
