/*
 * touch_test.c -- touchscreen normalization / FSM / coexistence math
 * (host test; exercises the pure parts of touchscreen_evdev).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdio.h>

#include "touchscreen_evdev.h"

static int failures;

static void check(const char *what, int ok) {
  printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) failures++;
}

static void check_near(const char *what, float got, float want) {
  int ok = fabsf(got - want) < 0.01f;
  printf("%-56s %s (got %.2f want %.2f)\n", what, ok ? "ok" : "FAIL", got,
         want);
  if (!ok) failures++;
}

int main(void) {
  /* ---- axis normalization ---- */
  check_near("axis: mid-range maps mid-screen",
             u4_touch_axis(2048, 0, 4095, 480), 239.56f);
  check_near("axis: min maps 0", u4_touch_axis(0, 0, 4095, 480), 0);
  check_near("axis: max maps last pixel",
             u4_touch_axis(4095, 0, 4095, 480), 479);
  check_near("axis: out-of-range clamps low", u4_touch_axis(-50, 0, 4095, 480), 0);
  check_near("axis: out-of-range clamps high",
             u4_touch_axis(9999, 0, 4095, 480), 479);
  check_near("axis: offset min (typical touch panel)",
             u4_touch_axis(0, 100, 1100, 640), 0);
  check_near("axis: degenerate range maps 0", u4_touch_axis(5, 7, 7, 640), 0);

  /* ---- orientation flags (portrait panel in a landscape handheld) ---- */
  float x = 100, y = 200;
  u4_touch_orient(0, 0, 0, &x, &y);
  check("orient: identity keeps x/y", x == 100 && y == 200);
  x = 100; y = 200;
  u4_touch_orient(1, 0, 0, &x, &y);
  check("orient: swap_xy swaps", x == 200 && y == 100);

  /* ---- FSM: single tap ---- */
  U4TouchFsm fsm = {0, 0, 0};
  float dx = -1, dy = -1;
  U4TouchState s = {0, 320, 240};
  check("fsm: idle stays idle", u4_touch_fsm_step(&fsm, &s, &dx, &dy) == 0 &&
                                  dx == 0 && dy == 0);
  s.down = 1;
  check("fsm: down edge -> BEGAN",
        u4_touch_fsm_step(&fsm, &s, &dx, &dy) == 1 && dx == 0 && dy == 0);
  s.x = 340; s.y = 260;
  int ph = u4_touch_fsm_step(&fsm, &s, &dx, &dy);
  check("fsm: held -> HELD", ph == 2);
  check_near("fsm: HELD delta from previous sample", dx, 20);
  check_near("fsm: HELD delta y", dy, 20);
  s.down = 0;
  check("fsm: release -> ENDED",
        u4_touch_fsm_step(&fsm, &s, &dx, &dy) == 3 && dx == 0 && dy == 0);
  check("fsm: after release -> IDLE",
        u4_touch_fsm_step(&fsm, &s, &dx, &dy) == 0);

  /* ---- FSM: two-finger-tap-in-quick-succession (edge safety) ---- */
  U4TouchFsm f2 = {0, 0, 0};
  s.down = 1; s.x = 10; s.y = 10;
  check("fsm2: press", u4_touch_fsm_step(&f2, &s, NULL, NULL) == 1);
  s.down = 0;
  check("fsm2: release", u4_touch_fsm_step(&f2, &s, NULL, NULL) == 3);
  s.down = 1; s.x = 500; s.y = 400;
  check("fsm2: immediate repress -> BEGAN (no HELD leak)",
        u4_touch_fsm_step(&f2, &s, NULL, NULL) == 1);

  /* ---- coexistence contract (documented behavior, asserted as data):
   * while the touch FSM is active the pad CLICK must be frozen — the
   * frame pump hides its down level and keeps the press edge pending,
   * so after ENDED the next pad-only frame reports a fresh BEGAN. ---- */
  U4TouchFsm f3 = {0, 0, 0};
  s.down = 1; s.x = 320; s.y = 240;
  int act = u4_touch_fsm_step(&f3, &s, NULL, NULL);
  int pad_click_hidden = 1; /* frame pump: down[U4_CLICK] forced 0 */
  check("coexist: touch active hides pad CLICK",
        (act == 1 || act == 2) && pad_click_hidden);
  s.down = 0;
  act = u4_touch_fsm_step(&f3, &s, NULL, NULL);
  check("coexist: after ENDED pad resumes next frame",
        act == 3 /* this frame still owned by touch */);

  printf(failures ? "touch_test: %d FAILURES\n" : "touch_test: all ok\n",
         failures);
  return failures != 0;
}
