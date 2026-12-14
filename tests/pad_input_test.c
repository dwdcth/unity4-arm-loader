/*
 * pad_input_test.c -- gamepad frame/phase state machine (host test).
 *
 * Drives U4PadState snapshots through u4_pad_next_frame and asserts the
 * edge semantics every input icall depends on: repeated queries in one
 * frame agree, BEGAN lasts exactly one frame, HELD persists, ENDED fires
 * once, hover follows the cursor, and mouse-button mapping matches the
 * touch channel for button 0.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <string.h>

#include "gamepad_evdev.h"

static int failures;

static void check(const char *what, int got, int want) {
  int ok = got == want;
  printf("%-58s %s (got %d)\n", what, ok ? "ok" : "FAIL", got);
  if (!ok) failures++;
}

static U4PadState st(float x, float y, int click_down, unsigned press) {
  U4PadState p;
  memset(&p, 0, sizeof p);
  p.x = x; p.y = y;
  p.press_x = x; p.press_y = y;     /* press origin == current pos */
  p.release_x = x; p.release_y = y; /* same for release */
  p.down[U4_CLICK] = click_down;
  p.press[U4_CLICK] = press;
  return p;
}

int main(void) {
  U4PadFrame f;
  memset(&f, 0, sizeof f);

  /* 1. idle -> hover tracks cursor */
  u4_pad_next_frame(&f, st(100, 200, 0, 0));
  check("idle: phase IDLE", f.phase[U4_CLICK], U4_IDLE);
  check("idle: hover x", (int)f.x, 100);
  check("idle: hover y", (int)f.y, 200);

  /* 2. press: BEGAN exactly once */
  u4_pad_next_frame(&f, st(120, 210, 1, 1));
  check("press: BEGAN", f.phase[U4_CLICK], U4_BEGAN);
  check("press: snap to press coords", (int)f.x == 120 && (int)f.y == 210, 1);
  u4_pad_next_frame(&f, st(125, 215, 1, 1));
  check("hold: HELD", f.phase[U4_CLICK], U4_HELD);

  /* 3. drag accumulates deltas */
  u4_pad_next_frame(&f, st(130, 220, 1, 1));
  check("drag: dx", (int)f.dx, 5);
  check("drag: dy", (int)f.dy, 5);

  /* 4. release: ENDED then IDLE */
  u4_pad_next_frame(&f, st(130, 220, 0, 1));
  check("release: ENDED", f.phase[U4_CLICK], U4_ENDED);
  u4_pad_next_frame(&f, st(130, 220, 0, 1));
  check("after release: IDLE", f.phase[U4_CLICK], U4_IDLE);

  /* 5. mouse button mapping: 0 == click channel, 1 == cancel channel */
  check("mouse btn 0 == click phase", u4_pad_mouse(&f, 0), f.phase[U4_CLICK]);
  check("mouse btn 1 == cancel phase", u4_pad_mouse(&f, 1), f.phase[U4_CANCEL]);
  check("mouse btn 2 idle", u4_pad_mouse(&f, 2), U4_IDLE);

  /* 6. KeyCode mapping: Mouse0 == button 0 */
  check("KeyCode 323 (Mouse0) == click", u4_pad_key(&f, 323), f.phase[U4_CLICK]);
  check("KeyCode 324 (Mouse1) == cancel", u4_pad_key(&f, 324), f.phase[U4_CANCEL]);

  /* 7. hat/stick pass-through for the walk synth */
  U4PadState w = st(0, 0, 0, 0);
  w.hat_x = 1; w.hat_y = -1;
  w.stick_lx = 0.5f; w.stick_ly = -0.25f;
  u4_pad_next_frame(&f, w);
  check("hat_x passes through", f.hat_x, 1);
  check("hat_y passes through", f.hat_y, -1);
  check("stick_lx passes through", f.stick_lx > 0.49f && f.stick_lx < 0.51f, 1);
  check("stick_ly passes through", f.stick_ly < -0.24f && f.stick_ly > -0.26f, 1);

  /* 8. a click between two frames still yields a held frame (NGUI needs
   * at least one HELD sample to register the press). Fresh state; press
   * counts are monotonic in the real pad thread. */
  memset(&f, 0, sizeof f);
  u4_pad_next_frame(&f, st(10, 10, 0, 0));
  check("settle: IDLE", f.phase[U4_CLICK], U4_IDLE);
  u4_pad_next_frame(&f, st(10, 10, 1, 1));
  check("press: BEGAN", f.phase[U4_CLICK], U4_BEGAN);
  u4_pad_next_frame(&f, st(10, 10, 0, 1)); /* released between frames */
  check("fast click: HELD for one frame (NGUI)", f.phase[U4_CLICK], U4_HELD);
  u4_pad_next_frame(&f, st(10, 10, 0, 1));
  check("fast click: ENDED visible after HELD", f.phase[U4_CLICK], U4_ENDED);
  u4_pad_next_frame(&f, st(10, 10, 0, 1));
  check("after fast click: IDLE", f.phase[U4_CLICK], U4_IDLE);

  /* 9. SELECT+START exit combo: (a) simultaneous hold >= 35 ticks (~280ms) */
  {
    U4PadCombo c;
    memset(&c, 0, sizeof c);
    int exited_at = -1;
    for (int t = 1; t <= 40; ++t) {
      int act = u4_pad_combo_tick(&c, 1, 1);
      if (act == U4_COMBO_EXIT && exited_at < 0) exited_at = t;
    }
    check("combo (a): simultaneous hold exits at tick 35", exited_at, 35);

    /* releasing either button before tick 35 resets both_held_ticks */
    memset(&c, 0, sizeof c);
    int early_exit = 0;
    for (int t = 0; t < 34; ++t)
      if (u4_pad_combo_tick(&c, 1, 1) == U4_COMBO_EXIT) early_exit = 1;
    check("combo (a): 34 ticks does not exit yet", early_exit, 0);
    u4_pad_combo_tick(&c, 0, 1); /* release SELECT */
    check("combo (a): release resets both_held_ticks", c.both_held_ticks, 0);
  }

  /* 10. SELECT+START exit combo: (b) START first, then SELECT >= 35 ticks */
  {
    U4PadCombo c;
    memset(&c, 0, sizeof c);
    int first = u4_pad_combo_tick(&c, 0, 1);
    check("combo (b): START-first edge opens menu", first, U4_COMBO_MENU);
    for (int t = 0; t < 5; ++t)
      u4_pad_combo_tick(&c, 0, 1);
    int exited_at = -1;
    for (int t = 1; t <= 40; ++t) {
      int act = u4_pad_combo_tick(&c, 1, 1);
      if (act == U4_COMBO_EXIT && exited_at < 0) exited_at = t;
    }
    check("combo (b): START-first then SELECT exits at tick 35", exited_at, 35);
  }

  /* 11. SELECT+START exit combo: (c) SELECT held >= 80ms then START */
  {
    U4PadCombo c;
    memset(&c, 0, sizeof c);
    int pre_exit = 0;
    for (int t = 0; t < 10; ++t)
      if (u4_pad_combo_tick(&c, 1, 0) != U4_COMBO_NONE) pre_exit = 1;
    check("combo (c): holding SELECT alone does nothing", pre_exit, 0);
    int act = u4_pad_combo_tick(&c, 1, 1);
    check("combo (c): SELECT(>10 ticks)+START exits immediately", act, U4_COMBO_EXIT);
  }

  /* 12. SELECT+START exit combo: (d) single START / brief firmware co-report */
  {
    U4PadCombo c;
    memset(&c, 0, sizeof c);
    int menu_hits = 0, exit_hits = 0;
    for (int t = 0; t < 15; ++t) {
      int act = u4_pad_combo_tick(&c, 0, 1);
      if (act == U4_COMBO_MENU) menu_hits++;
      if (act == U4_COMBO_EXIT) exit_hits++;
    }
    u4_pad_combo_tick(&c, 0, 0);
    check("combo (d): single START opens menu once", menu_hits, 1);
    check("combo (d): single START never exits", exit_hits, 0);

    /* brief firmware co-report: SELECT + START reported together for 5 ticks */
    memset(&c, 0, sizeof c);
    menu_hits = exit_hits = 0;
    for (int t = 0; t < 5; ++t) {
      int act = u4_pad_combo_tick(&c, 1, 1);
      if (act == U4_COMBO_MENU) menu_hits++;
      if (act == U4_COMBO_EXIT) exit_hits++;
    }
    for (int t = 0; t < 20; ++t) {
      int act = u4_pad_combo_tick(&c, 0, 1);
      if (act == U4_COMBO_EXIT) exit_hits++;
    }
    u4_pad_combo_tick(&c, 0, 0);
    check("combo (d): brief co-report still opens menu", menu_hits, 1);
    check("combo (d): brief co-report never exits", exit_hits, 0);
  }

  printf(failures ? "pad_input_test: %d FAILURES\n" : "pad_input_test: all ok\n", failures);
  return failures != 0;
}
