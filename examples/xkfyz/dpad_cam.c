/*
 * dpad_cam.c -- pure D-pad camera math (host-testable, no engine deps).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "dpad_cam.h"

#include <math.h>

static float clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

/* yaw step in degrees; a NaN limit pair (mx-mn NaN) fails the mx > mn
 * compare and falls through to the wrap path — safe by construction */
float u4_cam_orbit_step(float cur, float delta, float mn, float mx, int wrap360) {
  float next = cur + delta;
  if (mx > mn) {
    if (mx - mn < 359.0f)
      return clampf(next, mn, mx);
    if (!wrap360)
      return clampf(next, mn, mx);
    /* full-circle limits: wrap continuously into [mn, mn+360) so
     * [-180,180] maps 179+5 -> -176 with no wall at either end */
    float span = mx - mn;
    next = fmodf(next - mn, span);
    if (next < 0.0f) next += span;
    return mn + next;
  }
  if (!wrap360)
    return next;
  /* unconstrained yaw lives in [0,360): fmodf alone keeps the sign, so
   * re-add the period for negative results */
  next = fmodf(next, 360.0f);
  if (next < 0.0f) next += 360.0f;
  return next;
}

float u4_cam_clamp_step(float cur, float delta, float mn, float mx,
                        float fb_min, float fb_max) {
  if (mx > mn)
    return clampf(cur + delta, mn, mx);
  return clampf(cur + delta, fb_min, fb_max);
}

int u4_cam_unlock_bounds(float cur, float mn, float mx, float min_span,
                         float lo_scale, float hi_scale, float abs_lo,
                         float abs_hi, float *out_mn, float *out_mx) {
  if (mx - mn >= min_span)
    return 0; /* the scene's own bounds already move: keep them */
  cur = clampf(cur, abs_lo, abs_hi);
  float lo = clampf(cur * lo_scale, abs_lo, abs_hi);
  float hi = clampf(cur * hi_scale, abs_lo, abs_hi);
  if (lo > hi) {
    float t = lo;
    lo = hi;
    hi = t;
  }
  if (lo > cur) lo = cur;
  if (hi < cur) hi = cur;
  *out_mn = lo;
  *out_mx = hi;
  return 1;
}
