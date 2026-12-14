[简体中文](../PORTING-GUIDE.md) | **English**

# Porting guide: a new Unity 4.x ARM32 Android game

The golden rule: **the runtime never learns the game's name.** Every
game-specific fact (package name, class names, component names, menu
message strings) lives in a plugin translation unit and `game.ini`. The
workflow below keeps that boundary while you discover the facts.

## 0. What you need

- The game's APK (you own it), a Linux ARM target (or any armhf box to
  test on), zig, and the target's `libSDL2 / libGLESv2 / libEGL / libz /
  libgcc_s` copied into `lib/` (from the device: `scp` them out of
  `/usr/lib32` or wherever the distro keeps the 32-bit runtime).
- On the host: `python3` with `dnfile` + `dncil` for the IL audit.

## 1. Inventory the APK

```sh
unzip -l game.apk | egrep 'lib/armeabi|assets/bin/Data'
unzip -o game.apk 'lib/armeabi-v7a/*' 'assets/*' -d mygame/
```

Confirm the shape: `lib/armeabi-v7a/libmono.so`, `libunity.so`,
`libmain.so` with `ANativeActivity_onCreate` exported, and
`assets/bin/Data/Managed/Assembly-CSharp*.dll`. Unity 4.5–4.7 all fit;
older Mono layouts may need table tweaks in `so_util`/`sym_disk`.

Check the Unity version in `assets/bin/Data/data.unity3d` metadata or
the APK's `classes.dex` strings (`UnityPlayer` native list). The
TouchManager lazy-init offset (`libunity+0x5747f8`) in `unity_main.c` is
4.7-specific — verify or drop it for other versions.

## 2. First boot

Write a minimal `game.ini` (package name + apk) and use the empty
plugin:

```sh
make generic && scp build/u4loader DEVICE:/path/to/mygame/u4loader
```

Run from the device shell with stderr captured. The boot log tells you
exactly where it stops:

| Log line means | Next action |
|---|---|
| `*** UNRESOLVED import: "X"` | add a shim for X in `bionic_shims.c` / `gl_hooks.c` |
| `[got-patch]` lines | expected; signal family re-binding |
| `mono_jit_init_version` then silence | assembly load path issue; check `[redirect]`/`[shim] open()` lines |
| `[ICALL] takeover` lines | the engine is up; input pipeline is live |
| `FIRST nativeRender TRUE` | rendering works — go tune |

## 3. IL audit (before touching gameplay behavior)

```sh
python3 tools/il_audit.py --scan mygame/assets/bin/Data/Managed/Assembly-CSharp.dll
```

Answers you need before enabling the optimization defaults:

- Which classes implement `OnRenderImage` (the full effect list for
  `[fx] disable_components`)?
- Who calls `set_targetFrameRate` / `SetQualityLevel` (does the game
  fight the loader)?
- Is every `Application.LoadLevel` call site followed only by iterator
  bookkeeping? Only then keep `[timing] async_load = 1`.
- Any startup flow waiting on `WWW` (network)? → `[mono] www_force_done`.

## 4. Input bring-up

1. Check the `[EVDEV]` line names your pad and finds both sticks.
2. Touch UI first: the cursor + A-click path needs no game knowledge.
   Confirm with `U4_INDBG=1` (`[PAD] click @x,y` lines) and a tap file:
   `echo 320 240 > /dev/shm/u4_tap`.
3. If clicks land nowhere on NGUI UI, that is a game-specific collider
   problem — port the sweep from `examples/xkfyz/plugin_xkfyz.c`
   (`on_touch_poll`) and adjust the component names
   (UIEventListener/UIButton/UIInput) to the game's UI toolkit.
4. Walk mode: find the game's on-screen joystick object name (jadx the
   DLL or watch `GameObject::Find` traffic), implement
   `probe_walk_mode`, then measure `joy_x/joy_y/joy_r` from a
   screenshot.

## 5. JNI surface

Most channel-SDK traffic is satisfied by the generic stubs. Only add
plugin `jni_method_id`/`jni_call` entries when the boot log shows a
stub hit that correlates with a hang (e.g. a login gate returning
something the C# side cannot parse). Keep the plugin table minimal.

## 6. Performance pass

Work through [PERFORMANCE-TUNING.md](PERFORMANCE-TUNING.md) in order (fx gate → particle
cap → fixed_dt → AOT → SquashFS). Re-measure each scene class (menu /
homestead / town / battle) after every single change — the document's
A/B table exists because several "obvious" wins measured as null or
negative.

## 7. Packaging

- `game.ini` — every knob you validated, with comments.
- `launch.sh` — cwd into the game dir, `U4_SKIP_ONCREATE=1`, exec the
  loader with stderr to a file.
- Optional `data-aot.sqsh` + `tools/sqsh_pack_verify.sh` filled with
  your build's hashes.
- Ship the plugin source in-tree (`examples/<game>/plugin_<game>.c`)
  and run `make audit` — it fails if game identifiers leak into
  `runtime/`.

## 8. Legality checklist

- No game binaries, assets, saves or extracted artwork in the repo
  (`.apk/.dll/.so/.sqsh/.png/...` are hard-failed by `make audit`).
- Interop identifiers (class/package/component names) stay in the
  example's plugin + `game.ini` only.
- Tell users to bring their own copy; never link one.
