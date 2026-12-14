/*
 * prewarm_guard.h -- skip Unity 4.x Shuriken ParticleSystem prewarming.
 *
 * Level loads that instantiate prewarm-enabled particle systems burn
 * seconds of UnityMain inside StartAndFastForward: the prewarm loop
 * re-simulates the system for its whole duration at fixedDeltaTime
 * steps, evaluating every AnimationCurve for every particle (95% of
 * the reference game's lvl26 load window). Prewarming only exists to
 * make a looping effect look "already running" at spawn; on a scene
 * load screen the visual payoff is invisible.
 *
 * u4_prewarm_guard_install() locates StartAndFastForward by pattern
 * (the unique .rodata string "Precision issue while prewarming
 * particle system" and its position-independent GOTOFF reference),
 * walks back to the prologue and rebinds the single verified BL from
 * ParticleSystem::Simulate through a trampoline. No hardcoded
 * offsets; any other Unity 4.x build that does not match exactly
 * keeps the original call. The wrapper is pass-through unless
 * [particles] skip_prewarm = 1.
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

/* Print the compact telemetry summary (calls / skipped / slow). */
void u4_prewarm_guard_report(void);

#endif
