/*
 * dpad_cam_test.c -- D-pad camera math helpers (host test).
 *
 * Covers the OrbitCam yaw wrap/clamp semantics and the zoom/tilt clamp
 * with safe fallback bounds, plus the pad-side ownership policy
 * (u4_pad_cursor_mix / u4_walk_axis) that keeps left-stick walk and
 * right-stick cursor intact while the camera owns the D-pad.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "dpad_cam.h"
#include "gamepad_evdev.h"

static int failures;

static void check(const char *what, float got, float want) {
  int ok = fabsf(got - want) < 0.01f;
  printf("%-58s %s (got %.2f)\n", what, ok ? "ok" : "FAIL", (double)got);
  if (!ok) failures++;
}

int main(void) {
  /* 1. orbit yaw wrap in [0,360) when unconstrained */
  check("orbit wrap: 359 + 2 -> 1", u4_cam_orbit_step(359.0f, 2.0f, 0, 0, 1), 1.0f);
  check("orbit wrap: 1 - 2 -> 359", u4_cam_orbit_step(1.0f, -2.0f, 0, 0, 1), 359.0f);
  check("orbit wrap: 180 + 180 -> 0", u4_cam_orbit_step(180.0f, 180.0f, 0, 0, 1), 0.0f);
  check("orbit wrap: 0 - 0.5 -> 359.5",
        u4_cam_orbit_step(0.0f, -0.5f, 0, 0, 1), 359.5f);

  /* 2. orbit yaw clamps to the controller's own limits when constrained */
  check("orbit clamp: 88 + 5 clamps to 90",
        u4_cam_orbit_step(88.0f, 5.0f, 30.0f, 90.0f, 1), 90.0f);
  check("orbit clamp: 32 - 5 clamps to 30",
        u4_cam_orbit_step(32.0f, -5.0f, 30.0f, 90.0f, 1), 30.0f);
  check("orbit clamp: 60 + 5 stays inside",
        u4_cam_orbit_step(60.0f, 5.0f, 30.0f, 90.0f, 1), 65.0f);

  /* 2b. full-circle limits [-180,180] wrap continuously (no wall) */
  check("orbit wrap360 lim: 179 + 5 -> -176",
        u4_cam_orbit_step(179.0f, 5.0f, -180.0f, 180.0f, 1), -176.0f);
  check("orbit wrap360 lim: -179 - 5 -> 176",
        u4_cam_orbit_step(-179.0f, -5.0f, -180.0f, 180.0f, 1), 176.0f);
  check("orbit wrap360 lim: -180 - 5 -> 175",
        u4_cam_orbit_step(-180.0f, -5.0f, -180.0f, 180.0f, 1), 175.0f);
  check("orbit wrap360 lim: 0 + 360 -> 0",
        u4_cam_orbit_step(0.0f, 360.0f, -180.0f, 180.0f, 1), 0.0f);
  check("orbit wrap360 lim: [0,360] span also wraps",
        u4_cam_orbit_step(359.0f, 2.0f, 0.0f, 360.0f, 1), 1.0f);
  check("orbit full span no-wrap flag still clamps",
        u4_cam_orbit_step(179.0f, 5.0f, -180.0f, 180.0f, 0), 180.0f);

  /* 3. zoom/tilt clamp with the controller's own bounds */
  check("clamp_step: 38 + 5 clamps to 40",
        u4_cam_clamp_step(38.0f, 5.0f, 4.0f, 40.0f, 0, 0), 40.0f);
  check("clamp_step: 6 - 5 clamps to 4",
        u4_cam_clamp_step(6.0f, -5.0f, 4.0f, 40.0f, 0, 0), 4.0f);
  check("clamp_step: 20 - 3 stays inside",
        u4_cam_clamp_step(20.0f, -3.0f, 4.0f, 40.0f, 0, 0), 17.0f);

  /* 4. zoom/tilt falls back to safe bounds when max <= min (broken prefab) */
  check("clamp_step fb: inverted bounds use fallback max",
        u4_cam_clamp_step(38.0f, 5.0f, 0.0f, 0.0f, 4.0f, 40.0f), 40.0f);
  check("clamp_step fb: inverted bounds use fallback min",
        u4_cam_clamp_step(6.0f, -5.0f, 40.0f, 4.0f, 4.0f, 40.0f), 4.0f);
  check("clamp_step fb: equal bounds use fallback",
        u4_cam_clamp_step(20.0f, -3.0f, 7.0f, 7.0f, 10.0f, 80.0f), 17.0f);

  /* 4b. bounds unlock: locked prefabs widen around cur, generous ones stay */
  float mn, mx;
  check("unlock: generous span kept (returns 0)",
        u4_cam_unlock_bounds(12.0f, 4.0f, 40.0f, 1.5f, 0.5f, 2.0f, 3.5f,
                             20.0f, &mn, &mx) == 0, 1);
  check("unlock: near-span [7.9,8.1] still locked",
        u4_cam_unlock_bounds(8.0f, 7.9f, 8.1f, 1.5f, 0.5f, 2.0f, 3.5f,
                             20.0f, &mn, &mx) == 1 && mn == 4.0f && mx == 16.0f, 1);
  check("unlock: pinned dist [8,8] -> [4,16]",
        u4_cam_unlock_bounds(8.0f, 8.0f, 8.0f, 1.5f, 0.5f, 2.0f, 3.5f,
                             20.0f, &mn, &mx) == 1 && mn == 4.0f && mx == 16.0f, 1);
  check("unlock: pinned tilt [45,45] -> [22.5,67.5]",
        u4_cam_unlock_bounds(45.0f, 45.0f, 45.0f, 5.0f, 0.5f, 1.5f, 15.0f,
                             70.0f, &mn, &mx) == 1 && mn == 22.5f && mx == 67.5f, 1);
  check("unlock: wide tilt span kept",
        u4_cam_unlock_bounds(45.0f, 20.0f, 60.0f, 5.0f, 0.5f, 1.5f, 15.0f,
                             70.0f, &mn, &mx) == 0, 1);
  check("unlock: abs clamp caps the widened top",
        u4_cam_unlock_bounds(19.0f, 19.0f, 19.0f, 1.5f, 0.5f, 2.0f, 3.5f,
                             20.0f, &mn, &mx) == 1 && mn == 9.5f && mx == 20.0f, 1);
  check("unlock: cur outside abs range pulled inside",
        u4_cam_unlock_bounds(2.0f, 2.0f, 2.0f, 1.5f, 0.5f, 2.0f, 3.5f,
                             20.0f, &mn, &mx) == 1 && mn >= 3.5f && mn <= 2.0f * 2.0f &&
                                       mx >= 3.5f, 1);
  check("unlock: inverted bounds treated as locked",
        u4_cam_unlock_bounds(8.0f, 40.0f, 4.0f, 1.5f, 0.5f, 2.0f, 3.5f,
                             20.0f, &mn, &mx) == 1 && mn == 4.0f && mx == 16.0f, 1);

  /* 5. dpad-camera ownership: the hat leaves the cursor mix entirely;
    * left stick still reaches it in non-walk scenes, walk mode keeps the
    * right-stick-only cursor */
  float ox = -9.f, oy = -9.f;
  u4_pad_cursor_mix(0, 1, 1, -1, 0.25f, 0.5f, 0.1f, -0.2f, &ox, &oy);
  check("cursor mix: cam active drops hat (x)",
        ox, 0.25f + 1.6f * 0.1f);
  check("cursor mix: cam active drops hat (y)",
        oy, 0.5f + 1.6f * -0.2f);
  u4_pad_cursor_mix(1, 1, 1, 1, 0.9f, 0.9f, 0.25f, -0.5f, &ox, &oy);
  check("cursor mix: walk wins over cam (x)", ox, 1.6f * 0.25f);
  check("cursor mix: walk wins over cam (y)", oy, 1.6f * -0.5f);
  u4_pad_cursor_mix(0, 0, 1, 0, 0.0f, 0.0f, 0.0f, 0.0f, &ox, &oy);
  check("cursor mix: no owner keeps hat (x)", ox, 1.0f);
  u4_pad_cursor_mix(0, 0, 0, -1, 0.0f, 0.0f, 0.0f, 0.0f, &ox, &oy);
  check("cursor mix: no owner keeps hat (y)", oy, -1.0f);

  /* 6. walk drag source: stick alone under dpad-camera, stick + hat
    * otherwise (left-stick walk survives the camera taking the hat) */
  check("walk axis: cam active ignores hat", u4_walk_axis(0.4f, 1, 1), 0.4f);
  check("walk axis: no cam adds hat", u4_walk_axis(0.4f, 1, 0), 1.4f);
  check("walk axis: no cam, zero hat", u4_walk_axis(-0.6f, 0, 0), -0.6f);
  check("walk axis: cam active with hat held", u4_walk_axis(0.75f, -1, 1), 0.75f);

  printf(failures ? "dpad_cam_test: %d FAILURES\n" : "dpad_cam_test: all ok\n", failures);
  return failures != 0;
}
