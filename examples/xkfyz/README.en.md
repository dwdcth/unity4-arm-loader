[简体中文](README.md) | **English**

# 《侠客风云传》(Tale of Wuxia) — Unity 4.7 ARM32 handheld port

A complete, asset-free porting example for the unity4-arm-loader runtime:
the game runs natively (50–60 FPS) on a Powkiddy X35S class handheld
(RK3566 / Mali-G52 Panfrost / ROCKNIX / 640×480 / 1 GB RAM) with full
gamepad play.

> **You must own the game.** This repository contains no game data. The
> port is interoperability engineering: it loads YOUR copy's libraries
> and assets. Do not ask for or distribute the APK, DLLs, saves or
> artwork here.

## 1. What you need

- A legally obtained copy of the Android APK (TapTap channel,
  `com.bianfeng.xkdj.taptap`, Unity 4.7.2f1 Mono, armeabi-v7a).
- A Linux ARM (armhf) handheld with SDL2 + GLES2/EGL and ~1 GB RAM.
  Developed and measured on: Powkiddy X35S, ROCKNIX (glibc 2.40),
  640×480 panel, RK3566 (4×A55) with Mali-G52 (Panfrost).
- zig (for `zig cc -target arm-linux-gnueabihf`) and the target's
  runtime libraries in `lib/` (see the [main README](../../README.en.md) /
  [PORTING-GUIDE](../../docs/en/PORTING-GUIDE.md)).

## 2. Build

From the repository root:

```sh
make example-xkfyz                      # default VIDEO_BACKEND=all: SDL2 + native DMA-BUF/GBM/DRM
make VIDEO_BACKEND=sdl2 example-xkfyz   # conservative legacy build (SDL2 only)
make VIDEO_BACKEND=dmabuf example-xkfyz # pure DMA-BUF video (zero SDL_INIT_VIDEO/SDL_GL_*)
```

The display backend is not fixed at compile time: switch at runtime via
`./launch.sh --backend=<auto|dmabuf|kmsdrm|wayland|x11|sdl2>` or
`[display] backend` in `game.ini`; a backend that fails to initialize
falls back along the chain automatically (SDL2 as the final safety net).

## 3. Prepare the game directory (recommended: one-command SquashFS packager)

Run the packager against **your own** APK (requires `python3`, `unzip`,
and `mksquashfs`; the original APK is preserved untouched):

```sh
./examples/xkfyz/pack_from_apk.sh /path/to/your-xkfyz.apk ./xkfyz-dist
```

This builds `build/xkfyz_loader` (if not built yet), creates an
MT-enabled `game_core.apk`, extracts `lib/armeabi-v7a/{libunity,libmono,libmain}.so`,
packs all ~16,500 `assets/bin/Data/` files (with the MT-enabled `mainData`)
into a single LZ4-compressed SquashFS image (`data.sqsh`), leaves an empty
`assets/bin/Data/` mountpoint with writable `assets/Config/` outside the
image, and copies `xkfyz_loader`, `game.ini`, and `launch.sh`:

```
xkfyz-dist/
  xkfyz_loader            # from make example-xkfyz
  game.ini                # copy from examples/xkfyz/game.ini
  launch.sh               # auto-mounts data.sqsh in a private namespace
  game_core.apk           # MT-enabled APK (original APK preserved)
  data.sqsh               # LZ4 SquashFS of assets/bin/Data/
  lib/armeabi-v7a/        # libmono.so, libunity.so, libmain.so
  assets/bin/Data/        # empty mountpoint for data.sqsh
  assets/Config/          # writable config / saves outside the image
```

Copy `xkfyz-dist/` to your handheld (e.g. `/storage/roms/ports/xkfyz/`)
and run `./launch.sh`. When `data.sqsh` is present, `launch.sh` mounts it
read-only inside `unshare -m --propagation private` (and bind-mounts
`maptalk-fast.so` if present) so nothing leaks into the host namespace on
exit; if `data.sqsh` is absent, `launch.sh` cleanly falls back to loose
`assets/bin/Data/` files.

Manual loose-file fallback (if you prefer not to use SquashFS):

```sh
python3 tools/enable_threaded_rendering.py /path/to/your-xkfyz.apk /storage/roms/ports/xkfyz/game_core.apk
unzip -o /storage/roms/ports/xkfyz/game_core.apk 'lib/armeabi-v7a/*' 'assets/*' -d /storage/roms/ports/xkfyz/
```

Optional performance add-ons (each is a fallback-safe no-op when absent):

- `UnityEngine.dll.so`, `Assembly-CSharp-firstpass.dll.so` — AOT images
  built with `./xkfyz_loader . --aot-assembly <dll>` (needs
  `[mono] aot_extra = 1`, the default).
- `maptalk-fast.so` — dialog accelerator, see [patches/README.en.md](patches/README.en.md)
  (scene entry 6.2 s → 1.5 s).
- `tools/sqsh_pack_verify.sh` — on-device integrity verifier when
  migrating an existing loose-file install to SquashFS.

## 4. Controls (X35S layout)

| Input | Action |
|---|---|
| Left stick | Move virtual cursor; in town scenes (walk mode) walks the character via the on-screen joystick |
| D-pad | Camera control in 3D scenes (disable via `[input] dpad_camera`): left/right yaw continuously through the full 360°; up/down zoom (`dpad_camera_vertical = tilt` switches to pitch). Town-locked distance/tilt ranges are unlocked automatically while wall collision stays native; in 2D/UI scenes moves the cursor like the left stick |
| Right stick | Move the cursor (fast pointer) |
| A (east) | Click / confirm (virtual touch at the cursor) |
| B (south) | Cancel — injects Esc for battle targeting and closes the topmost open modal panel (settings, save/load, character, bag, quest, skills, shop, etc.) |
| X / Y (north/west) | Skill shortcuts (in-game skill panel mapping) |
| L1 / R1 | Next / tab |
| L2 | Hold to slow the cursor for small UI targets |
| R2 | Alternative confirm (thumb-free clicks) |
| R3 (right stick press) | Recenter the cursor |
| START | Open the in-game settings/save panel (guide overlay is hidden first) |
| SELECT + START | Exit the game (hold SELECT ≥80 ms + press START, or hold both ≥280 ms in any order) |
| L/R shoulder + ESC (keyboard) | Exit (frontend fallback) |

START's menu, B's Esc injection and the D-pad camera control are
game-plugin behavior (`plugin_xkfyz.c`); remap them there for a
different layout. While the D-pad owns the camera, the left stick keeps
walking and the right stick keeps steering the cursor, independently.

## 5. Measured performance (X35S, 640×480, defaults from game.ini)

| Scene | FPS (port) | Notes |
|---|---|---|
| Boot splash | — | fullscreen via `[video] splash_fix` (`[splash-vp] ... -> 0,0,640,480` in the log) |
| Main menu | ~59 | `WWW.isDone` forced (`[mono] www_force_done`) so the version-check coroutine finishes |
| Homestead bedroom (save slot 2) | ~59.6 | |
| Town outdoors M0005 (save slot 1) | ~52–55 | post-effect disable list + `fixed_dt=0.04` active |
| Luoyang opening (level 26) | ~52–55 | particle cap `max=150` active (see `[ps] clamped` lines) |

Per-knob measured gains: `[fx] occlusion_culling = 0` +2.1 FPS in town
M0005 (interleaved A/B); `[perf] force_neon = 1` +1.4 FPS; `[perf]
collider_cache = 1` −1.2 s per scene enter (100% warm-hit rate);
`[particles] skip_prewarm = 1` −4.7 s on lvl26 — the level 26 enter
frame drops to **8.1 s → 1.8 s** overall.

The optimization reasoning and A/B evidence for every knob live in
[docs/en/PERFORMANCE-TUNING.md](../../docs/en/PERFORMANCE-TUNING.md).

## 6. Troubleshooting / fallbacks

- **Black screen, audio only** — the GL negotiation failed; check the
  `egl_shim:` lines in `u4exec.txt`. Try `U4_GLVER=2`, then
  `U4_NO_FORCE_GLES=1`.
- **Boot hangs after the splash** — set `[mono] www_force_done = 1`
  (default on) and check `[ICALL] takeover` lines exist in the log.
- **Buttons do nothing** — the gamepad core logs `[EVDEV] ...` at boot;
  no line means no evdev device matched (name must contain
  joypad/gamepad/retrogame and expose ABS_X/ABS_Y).
- **Slow scene loads** — add the AOT images and/or the SquashFS data
  image (step 3); both degrade gracefully when missing.
- **Everything else** — [docs/en/PORTING-GUIDE.md](../../docs/en/PORTING-GUIDE.md) walks the full
  bring-up; [docs/en/CONFIG-REFERENCE.md](../../docs/en/CONFIG-REFERENCE.md) lists every knob.

## 7. Repository boundaries

Everything game-specific is in this directory. The runtime
(`runtime/`) is game-agnostic by construction and enforced by
`make audit`. To port a DIFFERENT Unity 4.x game, start from
`runtime/plugin_default.c` and your own `game.ini` — see
[docs/en/PORTING-GUIDE.md](../../docs/en/PORTING-GUIDE.md).
