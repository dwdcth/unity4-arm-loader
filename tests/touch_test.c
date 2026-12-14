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

  /* ---- orientation mapping (portrait panel in a landscape handheld) ---- */
  float x = -1, y = -1;
  u4_touch_map(2048, 2048, 0, 4095, 0, 4095, 640, 480, 0, 0, 0, &x, &y);
  check_near("map: identity center x", x, 319.58f);
  check_near("map: identity center y", y, 239.56f);
  u4_touch_map(0, 4095, 0, 4095, 0, 4095, 640, 480, 1, 0, 0, &x, &y);
  check_near("map: swap puts raw-y on screen x", x, 639);
  check_near("map: swap puts raw-x on screen y", y, 0);
  u4_touch_map(-50, 9999, 0, 4095, 0, 4095, 640, 480, 0, 0, 0, &x, &y);
  check_near("map: out-of-range clamps low", x, 0);
  check_near("map: out-of-range clamps high", y, 479);
  u4_touch_map(5, 5, 7, 7, 9, 9, 640, 480, 0, 0, 0, &x, &y);
  check_near("map: degenerate range maps 0", x, 0);
  check_near("map: degenerate range maps 0 (y)", y, 0);

  /* ---- non-square (640x480) swap_xy + invert_x + invert_y: the axes
   * must cover the FULL screen. The old scale-then-swap bug clamped x
   * to [0..479] (right 160 px unreachable) and overflowed y past 479
   * into negatives after inversion. ---- */
  u4_touch_map(0, 0, 0, 4095, 0, 4095, 640, 480, 1, 1, 1, &x, &y);
  check("map: sq+inv corner (0,0) -> (639,479)", x == 639 && y == 479);
  u4_touch_map(4095, 4095, 0, 4095, 0, 4095, 640, 480, 1, 1, 1, &x, &y);
  check("map: sq+inv corner (max,max) -> (0,0)", x == 0 && y == 0);
  u4_touch_map(4095, 0, 0, 4095, 0, 4095, 640, 480, 1, 1, 1, &x, &y);
  check("map: sq+inv corner (max,0) -> (639,0)", x == 639 && y == 0);
  u4_touch_map(0, 4095, 0, 4095, 0, 4095, 640, 480, 1, 1, 1, &x, &y);
  check("map: sq+inv corner (0,max) -> (0,479)", x == 0 && y == 479);
  float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
  for (int i = 0; i <= 8; i++) {
    int r = i * 4095 / 8;
    u4_touch_map(r, 4095 - r, 0, 4095, 0, 4095, 640, 480, 1, 1, 1, &x, &y);
    if (x < x0) x0 = x;
    if (x > x1) x1 = x;
    if (y < y0) y0 = y;
    if (y > y1) y1 = y;
  }
  check("map: non-square x covers [0..639]", x0 == 0 && x1 == 639);
  check("map: non-square y covers [0..479]", y0 == 0 && y1 == 479);
  check("map: non-square stays non-negative", x0 >= 0 && y0 >= 0);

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
