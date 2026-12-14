/*
 * prewarm_guard.h -- skip Unity 4.x Shuriken ParticleSystem prewarming.
 *
 * Level loads that instantiate prewarm-enabled particle systems burn
 * seconds of UnityMain: ParticleSystem::Play() sees prewarm+looping and
 * calls Simulate(this, dt=0.0f, restart=true); Simulate's restart path
 * calls StartAndFastForward(this, &out_dt, dt) — which only computes
 * maxLifetime into *out_dt (microseconds) — and THEN runs the heavy
 * part itself: Update1 + Update2(fixedTimeStep=1) feed out_dt into
 * UpdateModules, which divides it by fixedDeltaTime (0.02 s) and loops
 * hundreds/thousands of times through AnimationCurve::Evaluate. The
 * 6-second spike of the reference game's lvl26 load window lives in
 * that loop, not inside StartAndFastForward.
 *
 * u4_prewarm_guard_install() locates StartAndFastForward by pattern
 * (the unique .rodata string "Precision issue while prewarming
 * particle system" and its position-independent GOTOFF reference),
 * walks back to the prologue and rebinds the single verified BL from
 * ParticleSystem::Simulate through a trampoline. No hardcoded
 * offsets; any other Unity 4.x build that does not match exactly
 * keeps the original call.
 *
 * The wrapper fires ONLY on the exact Play()-automatic-prewarm
 * signature (prewarm == 1 && dt == 0.0f — manual script
 * Simulate(t > 0, true) stays untouched): it clears the descriptor's
 * prewarm byte for the duration of the call and, when the original
 * returns 1 with an out pointer, OVERWRITES *out_t with 0.0f after
 * reading it for telemetry. Simulate then runs Update1 once with
 * dt=0 (clean state init) and Update2 exits immediately
 * (accumulatedDt 0 < fixedDeltaTime 0.02 — zero loop iterations);
 * the next frame Play() starts normal playback. Diagnostics run even
 * when [particles] skip_prewarm = 0, so an A/B log proves what
 * happened on both arms.
 *
 * Call install() once right after libunity has been loaded (while
 * text_base/text_size still point at it) and report() at shutdown.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_PREWARM_GUARD_H
#define U4_PREWARM_GUARD_H

/* Scan libunity's .text (current text_base/text_size from so_util)
 * and hook the StartAndFastForward call site. Returns 1 when the
 * guard is armed (the bypass itself still obeys skip_prewarm). */
int u4_prewarm_guard_install(void);

/* Print the compact telemetry summary (calls / skipped / out_dt). */
void u4_prewarm_guard_report(void);

#endif
