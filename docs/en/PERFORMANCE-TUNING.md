[简体中文](../PERFORMANCE-TUNING.md) | **English**

# Performance tuning on RK3566 / Panfrost / 1 GB

Every claim below was measured on a Powkiddy X35S (RK3566, 4×A55,
Mali-G52 Panfrost, 640×480, ROCKNIX, glibc 2.40) with the GLSTATS/PERF
counters, one change at a time. Scene classes: menu, homestead
(bedroom), town outdoors (M0005), battle/opening (level 26).

## The order that worked (each step on top of the previous)

| Step | Change | Effect |
|---|---|---|
| 0 | baseline (input + rendering only) | menu 59; town M0005 ~38.6; lvl26 opening 35–41 |
| 1 | multi-camera post-effect disable (`[fx] disable_components`, sweep all active cameras every ~30 frames) | town 38.6 → **52+** (+14 FPS) |
| 2 | particle cap `[particles] max=150` (+ emission rescale + one-shot backlog clear) | lvl26 opening stable 52–55; snow/fog scenes stop saturating the vertex build |
| 3 | `[timing] fixed_dt=0.04` | battle scenes 46.5–47.5 → 48.9–49.8 (only battle-class win found) |
| 4 | `malloc_trim(0)` on `[fx] trim_level` | recovers ~40–80 MB after the opening's loading buffers; fewer later stalls on 1 GB |
| 5 | splash viewport stretch `[video] splash_fix` | fullscreen splash without a resolution war (see below) |
| 6 | AOT images + SquashFS | scene entries: dialog-heavy town 6.2 s → 1.5 s (with maptalk patch); Data mount read-only |

## The measured dead ends (do not re-litigate without new evidence)

- **`SetQualityLevel` / MSAA changes**: visible flashing; quality jumps
  also re-created the window mid-frame on this stack. The equivalent
  per-levers below are safe.
- **blendWeights / shadowDistance / pixelLightCount / farClipPlane /
  LODBias** (the `U4_*` env levers): every one measured null on this
  game's scenes. Kept as A/B levers; all default off.
- **Core pinning** UnityMain to one A55: starved the UnityWorker pool,
  dialog run dropped ~46 → 29 FPS. Reverted; all four cores are the
  same A55 anyway.
- **copytex skip** (dropping `glCopyTexSubImage2D`): broke
  the scene-init pipeline it feeds (55 → 31 FPS on the opening). The
  copy itself is not the cost; its consumers are.
- **Mesh-cache attrib shadow** (mirroring attrib state instead of
  querying): Unity resolves part of its GL through
  `eglGetProcAddress`, bypassing the import table — the mirror went
  stale and a VBO offset was mistaken for a client pointer (SIGSEGV).
  `mesh_cache.c` stays on authoritative `glGetVertexAttribiv` queries.
- **CRC fingerprint on the mesh-cache hit path**: forced a full-data
  software hash per lookup; NEON memcmp is faster on the A55. Full-byte
  compare is also the only CORRECT hit test — Unity reuses pointers
  with new contents.

## Splash fullscreen (why it looks like a hack)

Measured boot sequence: the game reads `Screen` (engine still reports
the 128×128 boot default) → picks its canvas → `SetResolution` → reads
`Screen` again to lay out the splash → draws. The engine's native size
only becomes real much later, so the layout read scales the splash into
a corner. Two coordinated fixes:

1. `Screen.get_width/height` icall override: after the game's
   `SetResolution` is seen and while the real icall still reports the
   boot default, report the panel size (before `SetResolution`, report
   the raw boot size so the canvas pick is unchanged).
2. Viewport stretch: in-bounds window-surface (FB0) sub-rect viewports
   are stretched to fullscreen for the first ~720 frames — including
   the render thread's `dlsym("glViewport")` path, which is why
   `dlsym` itself is wrapped in `gl_hooks.c`.

Log signature: `[splash-vp 0.00] 0,0 128x128 -> 0,0,640,480`.

## fixed_dt reasoning

Unity's default `fixedDeltaTime=0.02` = 50 Hz FixedUpdate/PhysX. This
game is turn-based tactics with no physics dependencies in the battle
loop (IL-audited); 0.04 halves the fixed-step work. 0.05 added nothing
over 0.04. The game may rewrite the field, so it is re-applied on the
~30-frame cadence; `U4_FIXEDDT_REPORT=1` logs the live value to prove
it stuck (`[dt] fixedDeltaTime=0.0400`).

## Particle cap mechanics

`maxParticles` alone lets the existing backlog live out its lifetime;
scaling only `emissionRate` never drains a saturated system. The pass
does all three: clamp max, rescale rate by `max_cap/maxp` (constant fill
time), and one `Internal_Clear` to drop the live backlog. A verify list
~5 s later proves the counts fell (`[ps-verify] systems=N`).

## Audio

FMOD output runs on an SDL2 queue with an explicit byte target
(blocks × frames, clamped 2–4) — `AudioTrack.write` semantics
(backpressure by blocking) map badly onto SDL's callback model and the
explicit bound prevents runaway latency. OpenSL ES players go through
the ring-buffer shim (512 KiB per player; 4 MiB rings measured as pure
BSS weight on a 1 GB device with zero underrun difference).

## Data path

`assets/bin/Data` on a read-only SquashFS mount (private namespace,
verified byte-identical with `tools/sqsh_pack_verify.sh`) saves ~1 GB
of page-cache churn on scene loads; AOT images are served from the
writable game dir via the dlopen shim (mono probes `<dll>.so` inside
the read-only mount; a missing/bad image silently degrades to JIT).
