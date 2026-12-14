[简体中文](../CONFIG-REFERENCE.md) | **English**

# Configuration reference

The loader reads `<game dir>/game.ini` once at startup. Lookup
precedence for every key:

1. environment variable `U4_<SECTION>_<KEY>` (uppercased, any
   non-empty value wins)
2. the INI value
3. the documented default

Sections/keys are case-insensitive; `;`/`#` comments, whitespace and
CRLF are tolerated. Types: strings, bools (`0/false/no/off` = false),
ints, floats, comma lists.

## [game]

| Key | Default | Meaning |
|---|---|---|
| `package` | `com.example.game` | package name the fake JNI reports (`getPackageName`/`getPackName`) |
| `obb_version` | `1` | `GetStaticIntField(OBB_VERSIONCODE)` answer |
| `apk` | `game_core.apk` | apk path passed to `nativeFile` (relative = game dir) |
| `assets_dir` | `assets` | base directory served by the AAssetManager shims |
| `skip_oncreate` | `1` | `1` = drive the UnityPlayer JNI lifecycle directly (skip `ANativeActivity_onCreate` and the NativeActivity ALooper/SDL input pump; `gamepad_evdev` owns input); `0` = run the classic NativeActivity glue |

## [display]

Display-backend selection and fallback chain. Backends that fail to
initialize fall through to the next entry with a logged reason (e.g. while
Sway runs, `kmsdrm` cannot take DRM master and lands on `sdl2`/Wayland
with zero visual disturbance). The chain is planned by pure logic in
`runtime/platform/u4_display_policy.c` and covered by the host unit test
`tests/display_backend_test.c`.

| Key | Default | Meaning |
|---|---|---|
| `backend` | `auto` | chain start: `auto` / `dmabuf` / `kmsdrm` / `wayland` / `x11` / `sdl2`. `auto` rules: with a `dmabuf_socket` set and dmabuf compiled in → `[dmabuf-ipc, sdl2]`; headless (no Wayland/X11) with dmabuf → `[kmsdrm, sdl2-kmsdrm, sdl2]`; otherwise `[sdl2]` (or `[kmsdrm]` alone when SDL2 is not compiled in). `U4_VIDEO_BACKEND` overrides this key; unknown names behave like `auto` (a configuration error under strict) |
| `strict_backend` | `0` | `1` = try only the requested backend, no fallback chain |
| `dmabuf_socket` | *(empty)* | DMA-BUF IPC socket path (DivKit-style external hardware-plane host). When set, `auto` prefers IPC. Wire format: [DMABUF-PROTOCOL.md](DMABUF-PROTOCOL.md); `U4_DMABUF_SOCKET` overrides |
| `drm_device` | *(empty)* | DRM device override: KMS card for the kmsdrm backend (default scans `/dev/dri/card0..3`), render node for dmabuf-ipc (default `/dev/dri/renderD128`). `U4_DRM_DEVICE` overrides |

Compile-time availability comes from `make VIDEO_BACKEND=all|sdl2|dmabuf`
(default `all`: both backends compiled in and runtime-switchable; the
dmabuf code `dlopen`s the device's `libgbm.so.1` / `libdrm.so.2` at
runtime, adding no link-time dependencies). The `sdl2` build ships no
native DMA-BUF code; the `dmabuf` build contains zero `SDL_INIT_VIDEO` /
`SDL_GL_*` calls (SDL still drives audio).

## [video]

| Key | Default | Meaning |
|---|---|---|
| `splash_fix` | `1` | stretch the boot splash to fullscreen while the engine reports its boot screen; also clamps sub-rect window viewports for the first ~720 frames |

## [fx]

| Key | Default | Meaning |
|---|---|---|
| `disable_components` | *(empty)* | comma list of component type names disabled on every active camera on every gameplay level (the image-effect kill list) |
| `keep_effects` | `0` | hard off-switch: never disable anything |
| `occlusion_culling` | `0` | `Camera.useOcclusionCulling` tri-state: `-1` never touches the game default; `0` forces the Umbra CPU software occlusion culling OFF on the camera sweep; `1` forces it ON. Default `0` is measurement-backed: town M0005 (Save0 slot 1 direct load, two interleaved A/B pairs) gained +2.06/+2.17 FPS steady-state at just +3% draw calls and +3.8% verts per frame (Panfrost absorbs the extra geometry — the scene is CPU-bound; Umbra is also the #1 UnityMain battle hotspot at ~2 ms/frame), and disabling culling can only over-draw, never drop geometry. Applied through the official `Camera::set_useOcclusionCulling` icall (integer bool in `r1`, same ABI as `Behaviour::set_enabled`); only cameras whose flag actually changes log one line (`[fx] cam "main" useOcclusionCulling -> 0`). Honors `keep_effects` and the fx gate |
| `all` | `1` | gating applies to every gameplay level (>= 2); `0` = per-level legacy mode |
| `legacy` | `0` | legacy mode: gate only `legacy_level` |
| `legacy_level` | `7` | the gated level in legacy mode |
| `opening_level` | *(unset)* | extra always-on level in legacy mode |
| `trim_level` | `0` | level that gets `malloc_trim(0)` after its load pass (0 = never) |

## [particles]

| Key | Default | Meaning |
|---|---|---|
| `max` | `150` | `ParticleSystem.maxParticles` clamp + rate rescale + one-shot backlog clear; `0` disables the pass |
| `skip_prewarm` | `1` | skip the Shuriken `Play()`-automatic prewarm (`Simulate(0.0f, true)` with `prewarm=1 && dt=0`): the original call only computes `maxLifetime`; the heavy work is Simulate's fixed-step module loop afterwards (per-curve evaluation at `fixedDeltaTime=0.02s` — a 60s request is 12,000 iterations per system). The skip zeroes the handed-back duration so that loop runs 0 iterations and playback starts normally next frame; the descriptor duration floor is `0.001s` (short looping systems qualify), and on the skip arm any `>= 5s` passthrough request is zeroed as a safety net. Diagnostics (`out_dt` stats, per-`BIG` and per-call lines) print on both arms. Measured on the X35S (4B, interleaved lvl26 A/B ×2 pairs, warm collider cache): `skip=1` skipped 22/22 calls (`out_dt_sum` 270s→0s; the 4×60s monsters Phase 4 missed were `len=0.3s` looping systems rejected by the old `len<1.0s` floor), and the `lvl 1->26` load frame went 6460.9→1799.3ms / 6651.8→1825.3ms (~4.7s faster), with steady FPS and the town scene (0 prewarm calls) unchanged. Trade-off: looping systems with the prewarm flag ramp up from t=0 instead of entering mid-cycle. `0` restores engine behavior |

## [timing]

| Key | Default | Meaning |
|---|---|---|
| `target_fps` | `60` | `Application.targetFrameRate` reapplied on level entry |
| `fixed_dt` | `0` | `Time.fixedDeltaTime` reapplied continuously (0 = leave the engine's 0.02; 0.04 halves the fixed-step cadence) |
| `async_load` | `1` | flip sync `Application.LoadLevel` onto the async worker path (IL-audit the call sites first!) |

## [audio]

| Key | Default | Meaning |
|---|---|---|
| `sample_rate` | `0` | `AudioSettings.outputSampleRate` (applied through the official `get_/set_outputSampleRate` icalls, reasserted on the level-entry sweep). `0` = keep the engine default; a value in `8000..48000` lowers FMOD's mixing rate. Guarded by `get() != set()`: an already-matching engine is never reset (FMOD is not disturbed unnecessarily). Measured (town M0005 paired A/B): the engine default is `24000`, and `22050` applies cleanly (`[audio] outputSampleRate 24000 -> 22050`) but the FPS delta is -0.21 (within variance) — FMOD mixing is off the bottleneck path on this handheld, so the default stays `0` as a verified opt-in knob |

## [perf]

| Key | Default | Meaning |
|---|---|---|
| `force_neon` | `1` | Serve the game a virtual `/proc/cpuinfo`: `Features` lines are rewritten with the 32-bit token names derived from this process's compat `AT_HWCAP` bits. Fixes NEON probes that rely on `/proc/cpuinfo` **only** (embedded DSP/codec probes grepping `strstr("neon")` over the first 512 bytes, plus Mono/third-party cpuinfo parsers), which mis-detect "no NEON" on AArch64 kernels because the Features line prints the 64-bit token `asimd` instead of `neon` (+1.4–1.6 FPS measured interleaved A/B on level 26). The engine's own skinning/vertex NEON dispatch resolves through `android_getCpuFeatures()` → `getauxval(AT_HWCAP)` and does not read `/proc/cpuinfo` — that path is already active with or without this shim. Armed only when the host really reports NEON (otherwise the real file is served: zero behavior difference); `0` = fully off |
| `collider_cache` | `1` | PhysX collision-mesh cook cache: pattern-scans libunity's `.text` for the two `NxCookConvexMesh` / `NxCookTriangleMesh` call sites inside `CookCollisionMesh` (zero hardcoded offsets — any other Unity 4.x build simply fails the scan and disables itself) and caches the cooked output keyed by a 128-bit content hash over every descriptor scalar plus the exact vertex / index / material-index bytes. Scene enters stop re-paying the cook (the reference game's lvl26 load spends ~2.0 s inside the PhysX Cooking SDK at 83.5%/70.4% CPU, re-run on every enter/reload/reboot). Hits replay the cached bytes verbatim through the real `NxStream::storeBuffer`; misses cook through a pass-through tee that captures the stream — integer-register ABI only, softfp-safe. Descriptors that cannot be hashed safely (NULL/degenerate fields, `pmap`) or an OOM capture bypass cleanly; `0` = fully off |
| `collider_cache_mb` | `16` | L1 RAM cache budget in MB (0–512). LRU eviction beyond the budget; a single cooked entry larger than the whole budget goes to disk only |
| `collider_cache_disk` | `1` | L2 persistent disk cache (`0` = RAM-only). Files `<dir>/<32-hex-hash>.u4cc` with a magic/version/hash/length/CRC32 header, every field validated on read (any mismatch deletes the entry and re-cooks); writes go through `<name>.tmp.<pid>.<seq>` + `rename()` so sudden power loss can never leave a torn collider file |
| `collider_cache_dir` | *(empty)* | disk cache directory override. Default: `<save_dir>/collider_cache` when `[paths] save_dir` is configured, else `./collider_cache` (the game dir, which is the working directory). `U4_PERF_COLLIDER_CACHE_DIR` overrides directly |

## [paths]

| Key | Default | Meaning |
|---|---|---|
| `save_dir` | *(empty)* | writable-path isolation: when set, every writable location the game derives (JNI `getFilesDir` / `getExternalFilesDir` / `getCacheDir` / `getStorageDir`, `ANativeActivity.internalDataPath/externalDataPath`, absolute `/data/data/<pkg>/...` style prefixes) is redirected into this directory (auto `mkdir -p` at startup), keeping the game directory (and its read-only SquashFS mount) 100% read-only. Also auto-wires `MESA_SHADER_CACHE_DIR = <save_dir>/shader_cache` (Mesa reads it exactly once at GLES2 context creation — this init runs before `SDL_Init`, so the timing is right; a user-set variable always wins and with no `save_dir` the variable is left completely untouched, preserving historical behavior), so shader compiles survive reboots on read-only mounts. Overridable via `U4_SAVE_DIR` (short alias) or `U4_PATHS_SAVE_DIR`. **Empty = bit-for-bit historical behavior** (writes stay inside the game dir) |
| `save_rel` | *(empty)* | optional: the game's own relative save folder name (e.g. `SaveData`). When set, relative writes under `./<save_rel>/...` move into `save_dir` too; matched only as a **complete path segment** (`SaveData2` does not match) |

## [input]

| Key | Default | Meaning |
|---|---|---|
| `swap_ab` | `0` | swap the A/B (east/south) mapping |
| `walk` | `1` | walk mode: left stick synthesizes the game's virtual joystick drag (plugin-gated), right stick drives the cursor |
| `joy_x` / `joy_y` | `83` / `73` | virtual joystick center in game input coords (walk mode) |
| `joy_r` | `40` | virtual joystick drag radius |
| `touchscreen` | `1` | physical touchscreen support (evdev multi-touch `ABS_MT_POSITION_X/Y` + `BTN_TOUCH`, or single-touch `ABS_X/Y` + `BTN_TOUCH`; MT-B slot/tracking-ID hygiene keeps a second finger off the pointer). While a finger is down the touchscreen owns the unified touch channel at top priority (driving both the `Input` icalls and `nativeInjectEvent` MotionEvents); the pad cursor / A-click freeze and resume cleanly after release. No-op (zero cost) on pad-only devices |
| `touch_swap_xy` | `0` | touchscreen axis swap (portrait panels mounted landscape) |
| `touch_invert_x` / `touch_invert_y` | `0` / `0` | touchscreen X / Y axis inversion |
| `dpad_camera` | `1` | D-pad camera control in 3D scenes (generic runtime mechanism): the plugin probes each frame whether a 3D camera controller on `Camera.main` takes over the D-pad; while one does, the left stick walks, the right stick moves the cursor and the D-pad controls the camera; 2D/UI scenes (no 3D controller) fall back to normal D-pad behavior. How the camera is driven is the plugin's choice — `examples/xkfyz` writes the game's `OrbitCam` `Rotation`/`Distance`/`Tilt` public fields directly in town/world (its LateUpdate applies damping/clamping/wall collision natively) and unlocks locked zoom/tilt bounds (town prefabs with `Min==Max`) once around the current value; battle enables the game `CameraControl`'s own `enableKeyRotate`/`enableMouseWheelZoom` and injects KeyCode Q/E + Mouse ScrollWheel. `0` disables completely |
| `dpad_camera_speed` | `90` | horizontal yaw rotation speed in degrees/sec (clamped 10..360); which field it drives is plugin-decided (`examples/xkfyz`: `OrbitCam.Rotation`; full 360° limits wrap continuously with no invisible wall) |
| `dpad_camera_vertical` | `zoom` | what D-pad Up/Down does: `zoom` = camera distance; `tilt` = pitch (half the yaw speed). In `examples/xkfyz` town writes `OrbitCam.Distance` / `OrbitCam.Tilt` respectively; battle has no tilt and still zooms via scroll |
| `dpad_camera_zoom_speed` | `12` | zoom speed in world units/sec (clamped 1..60; `examples/xkfyz`: `OrbitCam.Distance` step) |

## [mono]

| Key | Default | Meaning |
|---|---|---|
| `www_force_done` | `0` | force `WWW.isDone` true (boot flows waiting on network finish on their error path) |
| `aot_extra` | `1` | serve locally built `<dll>.so` AOT images from the game dir when mono probes them inside the read-only data mount |

## Runtime-only environment variables (no INI key)

Input/UI:
- `U4_MOUSE_SOURCE=1` — injected events report SOURCE_MOUSE /
  TOOL_TYPE_MOUSE (some UIs only read `Input.mousePosition`).
- `U4_SKIP_ONCREATE=0|1` — short env override for `[game] skip_oncreate`
  (default `1`, driving the UnityPlayer JNI lifecycle; `0` re-enables
  the NativeActivity glue).

GL negotiation (`egl_shim`):
- `U4_RES=WxH` — force the window size (auto-detected otherwise).
- `U4_GLVER=2|3` — force the GLES version (default: try 2 then 3).
- `U4_EXCL_FS=1` — exclusive fullscreen instead of borderless desktop.
- `U4_NO_FORCE_GLES=1`, `U4_ALLOW_DESKTOP_GL=1` — escape hatches for
  exotic stacks.
- `U4_SWAPINT=N` — force the swap interval.

Display backend (`[display]`, see above):
- `U4_VIDEO_BACKEND=<auto|dmabuf|kmsdrm|wayland|x11|sdl2>` — overrides
  `[display] backend` (`launch.sh` also offers `--backend=<...>` /
  `--strict-backend`).
- `U4_VIDEO_STRICT=1` — same as `[display] strict_backend = 1`.
- `U4_DMABUF_SOCKET=<path>` — same as `[display] dmabuf_socket`.
- `U4_DMABUF_SELFTEST=1` — run the DMA-BUF hardware self-test at startup
  (GBM+EGL+640x480 BO+FBO clear readback+dmabuf export, optionally 3
  frames to `U4_DMABUF_SOCKET`), print PASS and exit with status 0.

Diagnostics:
- `U4_DEBUG=1` — verbose `debugPrintf` to debug.log.
- `U4_INDBG=1` — gamepad/SDL/GL event traces.
- `U4_GLLOG / U4_GLERR / U4_VPLOG / U4_COPYTEX_DIAG` — GL call logs.
- `U4_GLSTATS=1` (+ `U4_DRAW_TOP=1`) — per-second GL counters from
  SwapBuffers.
- `U4_PERFLOG=1` / `U4_VERBOSE_LOG=1` — 5 s fps windows / ALOG dump.
- `U4_LVLTIME=1` (+ `U4_LVLFRAME=<ms>`, `U4_THRSAMP=<ms>`) — scene-load
  brackets + thread CPU sampler.
- `U4_PARTICLE_TRACE=1` — particle icall summaries.
- `U4_MB_LIST=1` / `U4_MB_OFF=A,B` — MonoBehaviour census / bulk
  disable.
- `U4_PARTICLE_LIST=1` / `U4_PARTICLE_SCALE=f` — particle listing /
  rate-only scaling.

Injection files (frame-pump consumed, created by you or scripts):
- `/dev/shm/u4_tap` — `"x y"` fires one touch (DOWN→MOVE→UP).
- `/dev/shm/u4_key` — `"<keycode>"` fires a key press.
- `/dev/shm/u4_msg` — `"GameObject|Method"` calls a C# handler via
  UnitySendMessage.
- `/dev/shm/u4_dpad` — `"<hx> <hy> <frames>"` (e.g. `"1 0 20"` = D-pad
  right for 20 frames) overrides the physical D-pad for N frames inside
  the main-thread input poll; used to verify D-pad camera control
  automatically.
- `touch /dev/shm/u4_shot` — dumps the backbuffer to
  `/dev/shm/u4_shot.raw` + `.txt`.

## Gamepad mapping (gamepad_evdev, fixed layout)

| Input | Action |
|---|---|
| Left stick / D-pad | cursor (or walk-drag in walk mode); with `[input] dpad_camera` on, the D-pad controls the camera in 3D scenes and the left stick walks alone |
| Right stick | cursor (fast, 1.6×) |
| A (east) / R2 | click (virtual touch) |
| B (south) | cancel (plugin may inject Esc/close-modals) |
| X (north) / Y (west) | skill1 / skill2 |
| R1 / L1 | skill3 / next |
| L2 held | slow cursor (fine UI targeting) |
| R3 | recenter cursor |
| START | plugin menu sequence (e.g. settings panel) |
| SELECT held + START | exit |
