/*
 * gamepad_evdev.h -- evdev gamepad core for the UnityPlayer loop.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_PAD_H
#define U4_PAD_H

enum {
  U4_CLICK, U4_CANCEL, U4_SKILL1, U4_SKILL2, U4_SKILL3, U4_NEXT, U4_ACTIONS
};
enum { U4_IDLE, U4_BEGAN, U4_HELD, U4_ENDED };

typedef struct {
  float x, y, press_x, press_y, release_x, release_y;
  int hat_x, hat_y;          /* dpad raw: -1/0/1 per axis */
  float stick_lx, stick_ly;  /* left stick raw -1..1 (walk synth source) */
  unsigned press[U4_ACTIONS];
  unsigned char down[U4_ACTIONS];
} U4PadState;

typedef struct {
  unsigned press[U4_ACTIONS];
  unsigned char phase[U4_ACTIONS];
  float x, y, dx, dy;
  int hat_x, hat_y;
  float stick_lx, stick_ly;
} U4PadFrame;

void u4_pad_start(int width, int height);
U4PadState u4_pad_snapshot(void);
void u4_pad_next_frame(U4PadFrame *frame, U4PadState pad);
int u4_pad_mouse(const U4PadFrame *frame, int button);
int u4_pad_key(const U4PadFrame *frame, int keycode);

/* Cursor mix / walk-axis policy (host-testable, pad_frame.c): the dpad
 * feeds the cursor only when neither walk mode nor the dpad-camera owns
 * it; the walk drag comes from the left stick alone under dpad-camera. */
void u4_pad_cursor_mix(int walk, int cam, int hat_x, int hat_y, float lx,
                       float ly, float rx, float ry, float *ox, float *oy);
float u4_walk_axis(float stick, int hat, int cam);

/* SELECT+START combo detector (called once per 8ms evdev sample tick):
 *   - SELECT held > 10 ticks (~80ms) then START pressed -> U4_COMBO_EXIT
 *   - SELECT and START both held >= 35 ticks (~280ms), any order -> U4_COMBO_EXIT
 *   - START pressed alone (or with brief firmware co-report) -> U4_COMBO_MENU */
enum { U4_COMBO_NONE = 0, U4_COMBO_MENU = 1, U4_COMBO_EXIT = 2 };

typedef struct {
  int select_ticks;
  int both_held_ticks;
  int start_prev;
} U4PadCombo;

int u4_pad_combo_tick(U4PadCombo *combo, int select_down, int start_down);

/* unity_main's frame pump owns this: 1 = a plugin-detected virtual
 * joystick owns the touch channel (walk mode); the pad then routes the
 * right stick alone to the cursor. gamepad_evdev only reads it. */
extern int u4_walk_now;

/* unity_main's main-thread input poll owns this: 1 = a plugin-detected 3D
 * camera controller owns the D-pad this frame; the pad then keeps the
 * hat out of the cursor mix (left stick walks / right stick moves the
 * cursor). gamepad_evdev only reads it. */
extern volatile int u4_dpad_cam_active;

#endif
