#!/bin/sh
# launch.sh -- EmulationStation / ROCKNIX launcher template for the
# 《侠客风云传》 port. Place next to the loader binary in the game dir.
#
# The frontend runs this script with the game's directory as cwd (or $1).
# It only touches files INSIDE the game dir.
set -u
GAMEDIR="${1:-$(dirname "$0")}"
cd "$GAMEDIR" || exit 1

export HOME=${HOME:-/storage}
export SDL_AUDIODRIVER=${SDL_AUDIODRIVER:-pulseaudio}
# Drive the UnityPlayer JNI lifecycle directly (bypasses the NativeActivity
# glue thread); game.ini carries everything else.
export U4_SKIP_ONCREATE=1

# Exit paths: SELECT(held)+START is handled by the gamepad core;
# L/R + ESC by the loader main loop; ESC+ENTER by the SDL layer.
exec ./xkfyz_loader . 2> ./u4exec.txt
