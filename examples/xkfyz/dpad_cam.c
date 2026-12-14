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

float u4_cam_orbit_step(float cur, float delta, float mn, float mx, int wrap360) {
  float next = cur + delta;
  if (mx > mn)
    return clampf(next, mn, mx);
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
