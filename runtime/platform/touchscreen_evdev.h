/*
 * touchscreen_evdev.h -- physical touchscreen input for the render loop.
 *
 * Reads a Linux evdev touchscreen (multi-touch ABS_MT_POSITION_X/Y with
 * BTN_TOUCH, or legacy single-touch ABS_X/Y + BTN_TOUCH), normalizes the
 * coordinates into the framebuffer screen space the virtual-input core
 * uses, and publishes a tiny snapshot for the UnityMain frame pump.
 *
 * Physical touch owns the unified touch channel while a finger is down:
 * the gamepad cursor and its A-click freeze (press edge held pending)
 * and replay cleanly after release — the same coexistence contract the
 * /dev/shm/u4_tap injection pump already implements.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_TOUCHSCREEN_H
#define U4_TOUCHSCREEN_H

/* Snapshot in SDL top-left framebuffer coordinates (the space
 * U4PadState's cursor and the tap-injection coordinates live in). */
typedef struct {
  unsigned char down; /* 1 while a finger is on the panel */
  float x, y;         /* last reported position, screen pixels */
} U4TouchState;

/* Scan /dev/input for a touchscreen and start the reader thread.
 * Returns 1 when armed, 0 when disabled by config or no device exists
 * (non-touch handhelds: the snapshot stays forever idle — zero cost). */
int u4_touch_start(int screen_w, int screen_h);

/* Latest published state (cheap; mutex-guarded copy). */
U4TouchState u4_touch_snapshot(void);

/* Edge FSM over snapshots: returns U4_IDLE / U4_BEGAN / U4_HELD /
 * U4_ENDED (phase codes shared with gamepad_evdev.h) and keeps the
 * previous position for delta computation. Pure — host-testable. */
typedef struct {
  unsigned char prev_down;
  float prev_x, prev_y;
} U4TouchFsm;
int u4_touch_fsm_step(U4TouchFsm *f, const U4TouchState *snap,
                      float *dx, float *dy);

/* Map one raw evdev axis value into screen pixels, clamped to [0, mx].
 * Pure — host-testable. */
float u4_touch_axis(int raw, int mn, int mx, int screen_px);

/* Full raw-pair -> screen mapping: normalize each axis to [0,1], apply
 * the orientation flags ([input] touch_swap_xy / touch_invert_x /
 * touch_invert_y, all default 0) in normalized space — correct on
 * non-square screens — then scale and clamp to the screen extents.
 * Pure — host-testable. */
void u4_touch_map(int raw_x, int raw_y, int x_mn, int x_mx, int y_mn,
                  int y_mx, int screen_w, int screen_h, int swap_xy,
                  int invert_x, int invert_y, float *x, float *y);

#endif
