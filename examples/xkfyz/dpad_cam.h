/*
 * dpad_cam.h -- pure D-pad camera math (host-testable, no engine deps).
 *
 * Used by plugin_xkfyz.c's on_dpad_camera to step the game camera's
 * yaw/zoom/tilt fields one frame at a time. Kept in its own translation
 * unit so tests/dpad_cam_test.c compiles it on the host.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_DPAD_CAM_H
#define U4_DPAD_CAM_H

/* Angle step for an orbit yaw field.
 * - usable partial limits (mx > mn, span < 359): clamp to [mn,mx];
 * - usable full-circle limits (span >= 359) with wrap360: wrap
 *   continuously into [mn, mn+360) so [-180,180] turns forever with no
 *   invisible wall at either end;
 * - broken/inverted limits (mx <= mn) with wrap360: unconstrained yaw
 *   wraps into [0,360). */
float u4_cam_orbit_step(float cur, float delta, float mn, float mx, int wrap360);

/* Linear step for a zoom/tilt field. Clamps to [mn,mx] when the
 * controller's own limits are usable; falls back to [fb_min,fb_max] when
 * they are inverted (mx <= mn — broken prefabs do ship that way). */
float u4_cam_clamp_step(float cur, float delta, float mn, float mx,
                        float fb_min, float fb_max);

/* Locked-bounds unlock. Town prefabs ship zoom/tilt pinned to a single
 * value (Min == Max, or a span too small to feel); the controller's
 * LateUpdate clamps every step straight back, so the pair must be
 * widened once around the current value.
 * - span (mx - mn) >= min_span: the scene's own bounds already move —
 *   return 0 and leave them untouched;
 * - otherwise compute lo = cur*lo_scale, hi = cur*hi_scale, clamp both
 *   into [abs_lo,abs_hi] (cur too) and guarantee out_mn <= cur <= out_mx;
 *   return 1 (caller writes the widened Min/Max fields back). */
int u4_cam_unlock_bounds(float cur, float mn, float mx, float min_span,
                         float lo_scale, float hi_scale, float abs_lo,
                         float abs_hi, float *out_mn, float *out_mx);

#endif
