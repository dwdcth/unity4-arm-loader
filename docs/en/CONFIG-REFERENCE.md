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

## [video]

| Key | Default | Meaning |
|---|---|---|
| `splash_fix` | `1` | stretch the boot splash to fullscreen while the engine reports its boot screen; also clamps sub-rect window viewports for the first ~720 frames |

## [fx]

| Key | Default | Meaning |
|---|---|---|
| `disable_components` | *(empty)* | comma list of component type names disabled on every active camera on every gameplay level (the image-effect kill list) |
| `keep_effects` | `0` | hard off-switch: never disable anything |
| `all` | `1` | gating applies to every gameplay level (>= 2); `0` = per-level legacy mode |
| `legacy` | `0` | legacy mode: gate only `legacy_level` |
| `legacy_level` | `7` | the gated level in legacy mode |
| `opening_level` | *(unset)* | extra always-on level in legacy mode |
| `trim_level` | `0` | level that gets `malloc_trim(0)` after its load pass (0 = never) |

## [particles]

| Key | Default | Meaning |
|---|---|---|
| `max` | `150` | `ParticleSystem.maxParticles` clamp + rate rescale + one-shot backlog clear; `0` disables the pass |

## [timing]

| Key | Default | Meaning |
|---|---|---|
| `target_fps` | `60` | `Application.targetFrameRate` reapplied on level entry |
| `fixed_dt` | `0` | `Time.fixedDeltaTime` reapplied continuously (0 = leave the engine's 0.02; 0.04 halves the fixed-step cadence) |
| `async_load` | `1` | flip sync `Application.LoadLevel` onto the async worker path (IL-audit the call sites first!) |

## [input]

| Key | Default | Meaning |
|---|---|---|
| `swap_ab` | `0` | swap the A/B (east/south) mapping |
| `walk` | `1` | walk mode: left stick synthesizes the game's virtual joystick drag (plugin-gated), right stick drives the cursor |
| `joy_x` / `joy_y` | `83` / `73` | virtual joystick center in game input coords (walk mode) |
| `joy_r` | `40` | virtual joystick drag radius |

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
- `touch /dev/shm/u4_shot` — dumps the backbuffer to
  `/dev/shm/u4_shot.raw` + `.txt`.

## Gamepad mapping (gamepad_evdev, fixed layout)

| Input | Action |
|---|---|
| Left stick / dpad | cursor (or walk-drag in walk mode) |
| Right stick | cursor (fast, 1.6×) |
| A (east) / R2 | click (virtual touch) |
| B (south) | cancel (plugin may inject Esc/close-modals) |
| X (north) / Y (west) | skill1 / skill2 |
| R1 / L1 | skill3 / next |
| L2 held | slow cursor (fine UI targeting) |
| R3 | recenter cursor |
| START | plugin menu sequence (e.g. settings panel) |
| SELECT held + START | exit |
