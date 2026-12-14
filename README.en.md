[简体中文](README.md) | **English**

# unity4-arm-loader

Run **Unity 4.x / ARM32 (`armeabi-v7a`) Android games natively** on
Linux ARM handhelds — RK3566 / Mali-G52 (Panfrost) / ROCKNIX class
hardware with ~1 GB RAM — as a lightweight C `so-loader` runtime plus a
complete, asset-free game porting example (《侠客风云传》, Tale of Wuxia)
that plays at 50–60 FPS with full gamepad control.

No Android, no container, no emulation: the game's own `libmono.so →
libunity.so → libmain.so` chain is loaded into RWX arenas, its
Bionic/Android/JNI expectations are satisfied by shim layers, SDL2
provides window/audio/input, and the host GLES2 driver renders.

## How it works (30 seconds)

```
game plugin (per game, e.g. examples/xkfyz)   ← all game-specific logic
        ▲ u4_plugin_t (weak-symbol override)
runtime/unity    engine driver: icall capture, virtual input, render
                loop, per-level optimization passes
runtime/platform EGL→SDL2 GLES2, OpenSL/FMOD→SDL2 audio, evdev pads and
                touchscreen, fake ANativeActivity/NDK surface, GL hooks
runtime/core     ELF32 ARM loader, Bionic↔glibc ABI bridges
runtime/config   game.ini (INI + U4_* env overrides)
```

See **[docs/en/ARCHITECTURE.md](docs/en/ARCHITECTURE.md)** for the full
story (boot sequence, the six `UnityEngine.Input` icalls we serve from a
per-frame frozen gamepad state, the softfp/pthread/setjmp ABI bridges,
and the config-driven optimization passes).

Input and storage are equally configurable: a physical evdev
touchscreen coexists with the gamepad cursor on the unified touch
channel (axis swap/invert flags); `[paths] save_dir` isolates every
writable path away from the game directory (which then stays 100%
read-only); `[perf] force_neon` serves `/proc/cpuinfo`-only 32-bit
NEON probes a compatible view on AArch64 kernels (the engine's own NEON
skinning path dispatches via `AT_HWCAP` and is unaffected); and
`[perf] collider_cache` caches PhysX collision-mesh cooks by content
hash (RAM LRU + CRC-validated disk layer) so scene enters stop
re-paying the cooking cost; `[particles] skip_prewarm` skips the
automatic prewarm fast-forward inside Shuriken `Play()` (X35S `lvl26`
load frame 6.5 s → 1.8 s; stacked with `collider_cache`, 8.1 s →
1.8 s / −78%); `[fx] occlusion_culling = 0` turns Umbra 3 CPU occlusion
culling off (+2.1 FPS interleaved A/B in X35S town M0005); `[input]
dpad_camera` drives 3D camera control from the D-pad (360° yaw +
zoom/tilt, leaving the left stick to walk and the right stick to steer
the cursor); and `[display] backend` switches at runtime across
`auto | dmabuf | kmsdrm | wayland | x11 | sdl2` with automatic
fallback (the zero-Wayland/X11 `dmabuf-ipc` path verified at 60 FPS on
X35S). Every key:
[docs/en/CONFIG-REFERENCE.md](docs/en/CONFIG-REFERENCE.md).

## Repository layout

| Path | Contents |
|---|---|
| `runtime/` | the game-agnostic runtime (enforced by `make audit`) |
| [`examples/xkfyz/`](examples/xkfyz/README.en.md) | complete Tale of Wuxia port: plugin, game.ini, launcher, AOT dialog patch, player guide |
| [`tools/`](tools/README.en.md) | offline porting helpers: IL audit, threaded-rendering patcher, texture repacker, SquashFS verifier, publish audit |
| `tests/` | host unit tests (`make test`) |
| `docs/en/` | [architecture](docs/en/ARCHITECTURE.md), [porting guide](docs/en/PORTING-GUIDE.md), [performance tuning](docs/en/PERFORMANCE-TUNING.md), [config reference](docs/en/CONFIG-REFERENCE.md), [DMA-BUF display protocol](docs/en/DMABUF-PROTOCOL.md) |

## Quick start

```sh
# 1. target runtime libs from the device (once)
scp DEVICE:/usr/lib32/{libSDL2*,libGLESv2*,libEGL*,libz*,libgcc_s*} lib/

# 2. build
make generic          # universal loader -> build/u4loader
make example-xkfyz    # + game plugin   -> build/xkfyz_loader
make test             # host unit tests
make audit            # publish-leak scan (must be 0 findings)

# display-backend compile switch (default all; runtime-switchable via
# [display] backend):
make VIDEO_BACKEND=all     # SDL2 + native DMA-BUF/GBM/DRM (default)
make VIDEO_BACKEND=sdl2    # conservative legacy build (SDL2 only)
make VIDEO_BACKEND=dmabuf  # pure DMA-BUF video (zero SDL_INIT_VIDEO/SDL_GL_*)

# 3. package your own Tale of Wuxia APK into a SquashFS handheld directory
./examples/xkfyz/pack_from_apk.sh /path/to/your.apk ./game-dist
```

Copy `./game-dist/` to your handheld and run `./launch.sh` (automatically
mounts `data.sqsh` in a private namespace, or falls back to loose `assets/`).
Full setup instructions live in [examples/xkfyz/README.en.md](examples/xkfyz/README.en.md);
porting a different game: [docs/en/PORTING-GUIDE.md](docs/en/PORTING-GUIDE.md).

## Measured performance (Powkiddy X35S, 640×480, defaults)

| Scene | FPS |
|---|---|
| Main menu | ~59 |
| Homestead bedroom | ~59.6 |
| Town outdoors (M0005) | ~52–55 |
| Battle / opening (level 26) | ~52–55 |

Scene loads shrank too: the level 26 enter frame went **8.1 s → 1.8 s**
(`[perf] collider_cache` + `[particles] skip_prewarm` combined, −78%).

How each number was earned (and which "obvious" optimizations measured
as null or negative): [docs/en/PERFORMANCE-TUNING.md](docs/en/PERFORMANCE-TUNING.md).

## Supported platforms

- **Target**: Linux armhf (glibc ≥ 2.31; developed against ROCKNIX
  glibc 2.40), SDL2, GLES2/EGL (Mali Panfrost verified; the EGL shim
  negotiates ES2→ES3 and rejects desktop-GL contexts), evdev gamepads.
  Optional native display backends: `kmsdrm` (direct GBM+DRM plane
  scanout, needs DRM master, auto-falls back to SDL2 while a compositor
  runs) and `dmabuf-ipc` (renders on the GPU render node and hands each
  frame to an external host as a DMA-BUF fd over a Unix socket — zero
  Wayland/X11, protocol in
  [docs/en/DMABUF-PROTOCOL.md](docs/en/DMABUF-PROTOCOL.md)). Both
  `dlopen` the device's own `libgbm.so.1` / `libdrm.so.2` at runtime, so
  they add no link-time dependencies.
- **Build host**: anything `zig cc -target arm-linux-gnueabihf` runs
  on (macOS/Linux). Host unit tests run anywhere with a C compiler.
- **Games**: Unity 4.x Mono armeabi-v7a NativeActivity titles
  (developed against Unity 4.7.2f1). The Unity 4.7-specific offsets are
  isolated and documented in the porting guide.

## Licensing & attribution

GPL-3.0-or-later — see [LICENSE](LICENSE). This project builds on the NextOS
sonic4ep2 so-loader framework (GPL-3, Krosu777/NextOS), the
syberia_arm64/lswtcs_arm64 fake-JNI approach (mtojek, Apache-2.0) and
the max_arm64 `so_util` lineage (Jaakko Lukkari / fgsfds / Andy
Nguyen); see [NOTICE](NOTICE) for the full lineage and
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for the bundled
cross-compilation headers (SDL2, GLES2/KHR, zlib).

**No commercial game assets** are included: no APKs, DLLs, saves or
artwork. Every game name that appears in the example exists solely as
interoperability information; users port games they legally own.
