[简体中文](README.md) | **English**

# patches -- optional AOT dialog-load accelerator

The game's town dialog loading runs a linear string scan over
`ClickMapTalkTypeNode` tables on UnityMain (measured 6.2 s per scene
entry on the RK3566). Mono AOT-compiling `Assembly-CSharp.dll` alone did
not help -- the scan is interpreted IL inside the AOT image.

## What lives here

- `maptalk.c` -- an arm32 hash-table lookup (`xk_lookup`) replacing the
  linear scan. No libc, no division, no stored pointers; all reads are
  little-endian byte-wise. Returns the matched node, NULL on a normal
  miss, or `(void*)1` on any anomaly (caller falls back to the original
  loop).
- `build_maptalk.py` -- builds `maptalk-fast.so` from **your own**
  extracted `Assembly-CSharp.dll`: disassembles the original method with
  the system assembler, splices in a call to `xk_lookup`, and compiles
  the result with `zig cc -target arm-linux-gnueabihf`.

## Build (on your own extracted DLL)

```sh
pip install capstone   # disassembler used by build_maptalk.py
python3 build_maptalk.py /path/to/your/game/assets/bin/Data/Managed/Assembly-CSharp.dll
# -> maptalk-fast.so
```

## Install

Copy `maptalk-fast.so` into the game dir. With `[mono] aot_extra = 1`
(default) the loader's dlopen shim serves it over the in-image
`Assembly-CSharp.dll.so`; a bad image falls back to the game's own AOT
(JIT degrade path) -- a perf no-op, never a crash.

Measured effect: dialog scene entry 6.2 s -> 1.5 s.

## Verify on device

`tools/sqsh_pack_verify.sh` (adapted with your build's hashes) can bind
`maptalk-fast.so` over the image's AOT inside a private mount namespace
so rollback = simply relaunch without it.

## Legal

You run these tools ONLY on a copy of the game YOU legally own. The
repository ships no game data and no prebuilt `maptalk-fast.so`.
