/*
 * pad_frame.c -- pure per-frame input state machine (host-testable).
 *
 * Advance once per Unity frame. Reading an icall must never consume an
 * edge: both the UI and the tiles may query the same button in the same
 * frame. Split from gamepad_evdev.c so the logic builds/tests anywhere
 * (the evdev sampler needs Linux).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "gamepad_evdev.h"

/* Advance once per Unity frame. Reading an icall must never consume an edge:
 * both the UI and the tiles may query the same button in the same frame. */
void u4_pad_next_frame(U4PadFrame *t, U4PadState pad) {
  t->dx = t->dy = 0;
  t->hat_x = pad.hat_x;
  t->hat_y = pad.hat_y;
  t->stick_lx = pad.stick_lx;
  t->stick_ly = pad.stick_ly;
  for (int i = 0; i < U4_ACTIONS; ++i) {
    int same = pad.press[i] == t->press[i];
    int phase = t->phase[i];
    if (phase == U4_BEGAN || phase == U4_HELD) {
      /* NGUI needs a held frame even when a tap fits between two frames. */
      int hold = (same && pad.down[i]) || (i == U4_CLICK && phase == U4_BEGAN);
      t->phase[i] = hold ? U4_HELD : U4_ENDED;
    } else if (!same) {
      t->press[i] = pad.press[i];
      t->phase[i] = U4_BEGAN;
    } else {
      t->phase[i] = U4_IDLE;
    }
  }
  if (t->phase[U4_CLICK] == U4_IDLE) {
    /* Hover must follow the cursor before the next click. */
    t->x = pad.x;
    t->y = pad.y;
  } else if (t->phase[U4_CLICK] == U4_BEGAN) {
    t->x = pad.press_x;
    t->y = pad.press_y;
  } else if (t->press[U4_CLICK] == pad.press[U4_CLICK]) {
    float x = pad.down[U4_CLICK] ? pad.x : pad.release_x;
    float y = pad.down[U4_CLICK] ? pad.y : pad.release_y;
    t->dx = x - t->x;
    t->dy = y - t->y;
    t->x = x;
    t->y = y;
  }
}

int u4_pad_mouse(const U4PadFrame *frame, int button) {
  if (button == 0) return frame->phase[U4_CLICK];
  if (button == 1) return frame->phase[U4_CANCEL];
  return U4_IDLE;
}

/* Cursor mix for the pad thread's 8 ms tick. The dpad feeds the cursor
 * only when neither walk mode nor the dpad-camera plugin owns it: in walk
 * mode the cursor tracks the right stick alone, under dpad-camera it
 * follows left + boosted right stick. Pure so it builds/tests anywhere
 * alongside the phase machine. */
void u4_pad_cursor_mix(int walk, int cam, int hat_x, int hat_y, float lx,
                       float ly, float rx, float ry, float *ox, float *oy) {
  if (walk) {
    *ox = 1.6f * rx;
    *oy = 1.6f * ry;
    return;
  }
  if (cam) {
    *ox = lx + 1.6f * rx;
    *oy = ly + 1.6f * ry;
    return;
  }
  *ox = hat_x ? (float)hat_x : lx + 1.6f * rx;
  *oy = hat_y ? (float)hat_y : ly + 1.6f * ry;
}

/* Walk-drag source axis: the left stick always feeds the synthesized
 * joystick drag; the dpad joins in only when the camera does not own it. */
float u4_walk_axis(float stick, int hat, int cam) {
  return cam ? stick : stick + (float)hat;
}

int u4_pad_key(const U4PadFrame *frame, int keycode) {
  /* Unity KeyCode.Mouse0 through Mouse6 share the mouse button phases. */
  if (keycode >= 323 && keycode <= 329) return u4_pad_mouse(frame, keycode - 323);
  switch (keycode) {
    case '1': return frame->phase[U4_SKILL1];
    case '2': return frame->phase[U4_SKILL2];
    case '3': return frame->phase[U4_SKILL3];
    case '\t': return frame->phase[U4_NEXT];
    default: return U4_IDLE;
  }
}

int u4_pad_combo_tick(U4PadCombo *c, int select_down, int start_down) {
  int sel = select_down ? 1 : 0;
  int sta = start_down ? 1 : 0;
  int start_edge = sta && !c->start_prev;
  c->start_prev = sta;

  if (sel) {
    if (c->select_ticks < 500) c->select_ticks++;
  } else {
    c->select_ticks = 0;
  }

  if (sel && sta) {
    if (c->both_held_ticks < 500) c->both_held_ticks++;
    if (c->both_held_ticks >= 35) return U4_COMBO_EXIT;
  } else {
    c->both_held_ticks = 0;
  }

  if (start_edge) {
    if (c->select_ticks > 10) return U4_COMBO_EXIT;
    return U4_COMBO_MENU;
  }
  return U4_COMBO_NONE;
}

