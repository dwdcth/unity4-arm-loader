[简体中文](../ARCHITECTURE.md) | **English**

# Architecture

unity4-arm-loader runs Unity 4.x / ARM32 (`armeabi-v7a`) Android game
libraries natively on a Linux ARM (armhf) system: the game's `.so` chain
is loaded into RWX arenas, its Bionic/Android expectations are satisfied
by shim layers, and the engine is driven through the same lifecycle a
real Android would use — with SDL2 providing the window/audio/input and
the host GLES2 driver providing rendering.

```
            ┌────────────────────────────────────────────────────────┐
            │                    game plugin (per game)               │
            │  examples/xkfyz/plugin_xkfyz.c  /  plugin_default.c     │
            │  channel-SDK fake JNI · menu msgs · collider fix · walk │
            └───────────────▲────────────────────────────────────────┘
                            │ u4_plugin_t (weak symbol override)
┌───────────────────────────┴─────────────────────────────────────────────┐
│ runtime/unity — Unity 4.x engine driver (game-agnostic)                 │
│  unity_main: lib chain load · icall capture · virtual input pipeline    │
│              render loop · /dev/shm injectors · optimization passes     │
│  jni_base:   fake JNIEnv/JavaVM vtables · RegisterNatives capture       │
│  mesh_cache: client-array -> VBO LRU cache (32/64 slots, byte budgets)  │
│  fx_gate · lvltime · partsim: per-level effect gate + profilers         │
├──────────────────────────────────────────────────────────────────────────┤
│ runtime/platform — device & OS surface                                   │
│  egl_shim: EGL -> SDL2 GLES2 (context negotiation, cursor/HUD overlay)   │
│  gl_hooks: GL import table + viewport clamp/splash stretch + GLSTATS    │
│  opensles_shim / fmod_sdl_audio: OpenSL ES + FMOD -> SDL2 audio         │
│  gamepad_evdev + pad_frame: evdev pads -> per-frame input state machine │
│  android_shim: fake ANativeActivity/native_app_glue/ALooper/NDK stubs   │
├──────────────────────────────────────────────────────────────────────────┤
│ runtime/core — ELF32 ARM loader & Bionic compatibility                  │
│  so_util: PT_LOAD arenas · R_ARM_* relocs · override resolution         │
│  sym_disk: per-module .dynsym resolution from the on-disk .so           │
│  bionic_shims: C++ EABI · signals/sem/sysconf · virtual libandroid      │
│  pthread_bridge: bionic pthread storage -> glibc objects                │
│  softfp_shim: pcs("aapcs") wrappers for every float crossing             │
│  stdio_shim: __sF FILE array · ctype tables · save fsync                │
├──────────────────────────────────────────────────────────────────────────┤
│ runtime/config — u4_config: zero-dep INI + U4_* env override            │
└──────────────────────────────────────────────────────────────────────────┘
```

## Boot sequence

1. **config** — `game.ini` from the game dir is parsed; every lookup is
   `U4_<SECTION>_<KEY>` env first, then INI, then default.
2. **fake environment** — `android_shim_init()` builds the fake
   `ANativeActivity` (carrying the fake JNI vm/env), an SDL2 window is
   created through the EGL shim's GLES negotiation.
3. **library chain** — `so_load` maps each library's PT_LOAD segments
   into an mmap'd RWX arena (`libmono` 48 MB → `libunity` 256 MB →
   `libmain` 32 MB), applies R_ARM_* relocations, and resolves UNDEF
   imports against a merged table: framework overrides + bionic shims +
   pthread bridge, then the softfp bridge, then `dlsym(RTLD_DEFAULT)`.
   After each library loads, its exported dynsym is snapshotted and
   merged into the provider table for the NEXT library, so libunity
   resolves against libmono and libmain against both.
4. **GOT re-binding** — each module's REL tables are walked a second
   time to rewrite the signal/pthread/sem family and
   `mono_add_internal_call` to our shims (libmono binds before the shim
   chain exists; a stale glibc binding derefs a bionic `pthread_t` as a
   glibc thread struct and crashes).
5. **engine start** — the JNI_OnLoad chain runs from the main thread
   (RegisterNatives is captured), then either
   `ANativeActivity_onCreate` (classic glue path) or, with
   `U4_SKIP_ONCREATE=1`, the UnityPlayer JNI lifecycle is driven
   directly: `nativeFile(apk) → initJni → nativeInitWWW →
   nativeRecreateGfxState → nativeResize → nativeSetDefaultDisplay →
   nativeResume`, then `nativeRender` on its own thread.

## The virtual input pipeline

Unity 4.7's engine-side touch dispatch cannot complete under the fake
environment, so the loader takes over the `UnityEngine.Input` icalls at
the `mono_add_internal_call` level:

- `gamepad_evdev` samples the pad at 125 Hz into a `U4PadState`
  (cursor, press counters, sticks, hat).
- The render thread advances a frozen `U4PadFrame` once per frame —
  every icall in that frame therefore reads identical edges.
- `Input.GetTouch/touchCount/mousePosition/GetMouseButton*`/
  `GetKey*Int` are served from that frame; Mouse0 (KeyCode 323) IS the
  touch channel, Mouse1 is the independent cancel button.
- Native-motion injection rides in parallel: `/dev/shm/u4_tap` ("x y")
  fires a MotionEvent DOWN→MOVE→MOVE→UP through
  `nativeInjectEvent`, `/dev/shm/u4_key` a KeyEvent, and
  `/dev/shm/u4_msg` ("GameObject|Method") a `UnitySendMessage`.
- Walk mode: when the plugin confirms the game's virtual-joystick
  object exists, the left stick + dpad synthesize its drag
  (BEGAN→MOVED/STATIONARY→ENDED) around `[input] joy_x/joy_y/joy_r`,
  and the cursor follows the right stick alone.

## ABI bridges (why so many)

| Boundary | Problem | Bridge |
|---|---|---|
| game code → host libc/libm/GLES | game is softfp (AAPCS base), host is hardfp | `softfp_shim.c` pcs("aapcs") wrappers for every float-taking import; icall floats cross as raw `uint32_t` bits |
| game pthread objects vs glibc | bionic mutex/cond are smaller; glibc writes past them | `pthread_bridge.c` treats bionic storage as a pointer slot, lazily allocates the real glibc object |
| setjmp inside Unity's TLS context | glibc setjmp writes a 392-byte layout over the caller's 268-byte context | `b_setjmp/b_longjmp` naked functions snapshot only the 104-byte AAPCS state |
| mono's SIGSEGV-based NullReferenceException | must reach mono; software re-raises must not loop | `u4_sigaction` converts both ways and wraps SIGSEGV/SIGILL with a write(2)-safe scene dump |
| `__gnu_Unwind_Find_exidx` | custom arenas are invisible to dl_iterate_phdr | delegates to the host implementation; games rely on the setjmp bridge for their own EH |
| sysconf(39) | bionic `_SC_PAGESIZE` ≠ glibc 39 | translated in `u4_sysconf` (garbage would corrupt `mono_pagesize`) |
| `sem_t` layout | bionic 16 B vs glibc 32 B | futex-based reimplementation |

## Optimization passes (per-frame, config-driven)

- **fx gate** — on every gameplay level, every active camera (via the
  self-verifying `Camera.allCameras` walk) has each component named in
  `[fx] disable_components` disabled; `[fx] trim_level` returns the
  loading buffers with `malloc_trim(0)`.
- **particle cap** — `FindObjectsOfType(ParticleSystem)` (fallback: a
  deduped camera-root tree walk) clamps `maxParticles` to
  `[particles] max`, rescales the emission rate to keep fill time, and
  drops the live backlog once via `Internal_Clear`; a verify pass ~5 s
  later re-lists the systems.
- **splash stretch** — while the engine still reports its 128×128 boot
  screen, `Screen.get_width/height` report the panel size and in-bounds
  window viewports are stretched to fullscreen (both in the import table
  and through the `dlsym("glViewport")` path libunity's render thread
  uses).
- **mesh cache** — Unity 4.x reuses client array pointers across meshes;
  Panfrost stages the whole interleaved span per attribute per draw.
  `mesh_cache.c` mirrors qualifying client spans into VBOs behind a
  32-vertex/64-index LRU with combined byte budgets and full-byte NEON
  comparison (pointers get reused with new contents; CRC shortcuts
  measured slower than NEON memcmp on the A55).
- **timing** — `[timing] fixed_dt` re-applies
  `Time.fixedDeltaTime` (0.04 halves the FixedUpdate cadence for
  turn-based games), `target_fps` applies
  `Application.targetFrameRate`, `async_load` flips sync
  `Application.LoadLevel` onto the worker path (IL-audit first!).

## Profiling hooks (opt-in)

- `U4_LVLTIME=1` (+ `U4_THRSAMP=200`) — scene-load brackets and a
  `/proc`-based thread CPU sampler that separates "UnityMain computed"
  from "other threads worked" from "waiting on storage".
- `U4_PARTICLE_TRACE=1` — `[PARTSIM]` summaries of
  `ParticleSystem.Internal_Simulate/Play/Clear`.
- `U4_GLSTATS=1` (+ `U4_DRAW_TOP=1`) — per-second GL call counters
  (draws, verts, FBO binds, copyTex/readPx, mesh-cache hit ratio) ticked
  from SwapBuffers.
- `[PERF]` lines — 5 s window fps/avg/max frame times from the
  presenter.
