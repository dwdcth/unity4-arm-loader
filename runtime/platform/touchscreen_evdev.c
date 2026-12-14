/*
 * touchscreen_evdev.c -- see touchscreen_evdev.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "touchscreen_evdev.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../config/u4_config.h"

#ifdef __linux__
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

static pthread_mutex_t g_touch_lock = PTHREAD_MUTEX_INITIALIZER;
static U4TouchState g_touch;
static int g_screen_w, g_screen_h;
/* orientation flags resolved once (portrait panels mounted landscape) */
static int g_swap_xy, g_inv_x, g_inv_y;

U4TouchState u4_touch_snapshot(void) {
  pthread_mutex_lock(&g_touch_lock);
  U4TouchState t = g_touch;
  pthread_mutex_unlock(&g_touch_lock);
  return t;
}

/* ---- pure helpers (host-testable) ---- */

float u4_touch_axis(int raw, int mn, int mx, int screen_px) {
  if (mx <= mn || screen_px < 1) return 0;
  float v = (float)(raw - mn) / (float)(mx - mn) * (float)(screen_px - 1);
  if (v < 0) v = 0;
  if (v > screen_px - 1) v = (float)screen_px - 1;
  return v;
}

/* Map raw panel coordinates to screen pixels: normalize each axis to
 * [0,1], apply the orientation flags in NORMALIZED space, then scale
 * to the screen extents and clamp. Swapping AFTER scaling (the old
 * code) clamps each axis against the wrong extent on a non-square
 * panel: on 640x480 x could never reach the right 160 px and an
 * inverted y went negative. */
void u4_touch_map(int raw_x, int raw_y, int x_mn, int x_mx, int y_mn,
                  int y_mx, int screen_w, int screen_h, int swap_xy,
                  int invert_x, int invert_y, float *x, float *y) {
  float nx = 0, ny = 0;
  if (x_mx > x_mn) nx = (float)(raw_x - x_mn) / (float)(x_mx - x_mn);
  if (y_mx > y_mn) ny = (float)(raw_y - y_mn) / (float)(y_mx - y_mn);
  if (nx < 0) nx = 0;
  if (nx > 1) nx = 1;
  if (ny < 0) ny = 0;
  if (ny > 1) ny = 1;
  if (swap_xy) { float t = nx; nx = ny; ny = t; }
  if (invert_x) nx = 1.0f - nx;
  if (invert_y) ny = 1.0f - ny;
  float px = screen_w > 1 ? (float)(screen_w - 1) : 0.0f;
  float py = screen_h > 1 ? (float)(screen_h - 1) : 0.0f;
  float fx = nx * px, fy = ny * py;
  if (fx > px) fx = px;
  if (fy > py) fy = py;
  if (x) *x = fx;
  if (y) *y = fy;
}

int u4_touch_fsm_step(U4TouchFsm *f, const U4TouchState *snap, float *dx,
                      float *dy) {
  if (dx) *dx = 0;
  if (dy) *dy = 0;
  if (!f || !snap) return 0 /*U4_IDLE*/;
  int phase;
  if (snap->down && !f->prev_down) {
    phase = 1 /*U4_BEGAN*/;
  } else if (snap->down && f->prev_down) {
    phase = 2 /*U4_HELD*/;
    if (dx) *dx = snap->x - f->prev_x;
    if (dy) *dy = snap->y - f->prev_y;
  } else if (!snap->down && f->prev_down) {
    phase = 3 /*U4_ENDED*/;
  } else {
    phase = 0 /*U4_IDLE*/;
  }
  f->prev_down = snap->down;
  f->prev_x = snap->x;
  f->prev_y = snap->y;
  return phase;
}

/* ---- device discovery + reader thread (Linux only; the pure helpers
 * above stay host-compilable for unit tests) ---- */
#ifdef __linux__

static int has_bit(const unsigned char *bits, int code) {
  return (bits[code / 8] >> (code % 8)) & 1;
}

/* A touchscreen reports BTN_TOUCH plus either multi-touch
 * ABS_MT_POSITION_X/Y or legacy single-touch ABS_X/Y. Gamepads report
 * ABS_X/Y sticks but never BTN_TOUCH, so they are excluded here and
 * stay owned by gamepad_evdev. */
static int open_touchscreen(int *axis_x, int *axis_y, struct input_absinfo *ax,
                            struct input_absinfo *ay) {
  glob_t nodes = {0};
  int fd = -1;
  if (glob("/dev/input/event*", 0, NULL, &nodes) != 0) return -1;
  for (size_t i = 0; i < nodes.gl_pathc && fd < 0; ++i) {
    int f = open(nodes.gl_pathv[i], O_RDONLY | O_CLOEXEC);
    if (f < 0) continue;
    unsigned char abs[(ABS_CNT + 7) / 8] = {0};
    unsigned char key[(KEY_CNT + 7) / 8] = {0};
    if (ioctl(f, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0 ||
        ioctl(f, EVIOCGBIT(EV_KEY, sizeof key), key) < 0 ||
        !has_bit(key, BTN_TOUCH)) {
      close(f);
      continue;
    }
    int x_code = -1, y_code = -1;
    struct input_absinfo sx, sy;
    if (has_bit(abs, ABS_MT_POSITION_X) && has_bit(abs, ABS_MT_POSITION_Y) &&
        ioctl(f, EVIOCGABS(ABS_MT_POSITION_X), &sx) == 0 &&
        ioctl(f, EVIOCGABS(ABS_MT_POSITION_Y), &sy) == 0 &&
        sx.maximum > sx.minimum && sy.maximum > sy.minimum) {
      x_code = ABS_MT_POSITION_X;
      y_code = ABS_MT_POSITION_Y;
    } else if (has_bit(abs, ABS_X) && has_bit(abs, ABS_Y) &&
               ioctl(f, EVIOCGABS(ABS_X), &sx) == 0 &&
               ioctl(f, EVIOCGABS(ABS_Y), &sy) == 0 &&
               sx.maximum > sx.minimum && sy.maximum > sy.minimum) {
      x_code = ABS_X;
      y_code = ABS_Y;
    } else {
      close(f);
      continue;
    }
    fd = f;
    *axis_x = x_code;
    *axis_y = y_code;
    *ax = sx;
    *ay = sy;
    fprintf(stderr, "[TOUCH] %s axes=%d,%d raw_x=[%d..%d] raw_y=[%d..%d]\n",
            nodes.gl_pathv[i], x_code, y_code, sx.minimum, sx.maximum,
            sy.minimum, sy.maximum);
  }
  globfree(&nodes);
  return fd;
}

/* The reader only tracks the FIRST contact (slot 0): Unity 4.x
 * mouse/touch injection on this pipeline is single-pointer, so other
 * contacts must never move the slot-0 position stream. MT-B panels
 * report per-contact events after an ABS_MT_SLOT selector; tracking
 * IDs carry the lift as -1 (panels that omit BTN_TOUCH entirely still
 * work). */
typedef struct {
  int axis_x, axis_y;
  struct input_absinfo ax, ay;
} TouchCal;

static void publish(int down, int raw_x, int raw_y, const TouchCal *c) {
  float x, y;
  u4_touch_map(raw_x, raw_y, c->ax.minimum, c->ax.maximum, c->ay.minimum,
               c->ay.maximum, g_screen_w, g_screen_h, g_swap_xy, g_inv_x,
               g_inv_y, &x, &y);
  pthread_mutex_lock(&g_touch_lock);
  g_touch.down = (unsigned char)(down ? 1 : 0);
  g_touch.x = x;
  g_touch.y = y;
  pthread_mutex_unlock(&g_touch_lock);
}

static void *touch_thread(void *unused) {
  (void)unused;
  int waiting = 0;
  const char *trace = getenv("U4_INDBG");
  int dbg = trace && atoi(trace) != 0;
  for (;;) {
    TouchCal cal;
    int fd = open_touchscreen(&cal.axis_x, &cal.axis_y, &cal.ax, &cal.ay);
    if (fd < 0) {
      if (!waiting) {
        waiting = 1;
        if (dbg) fprintf(stderr, "[TOUCH] no touchscreen under /dev/input\n");
      }
      sleep(1);
      continue;
    }
    waiting = 0;
    int down = 0, raw_x = 0, raw_y = 0;
    int slot = 0; /* MT-B: the contact the next ABS_MT_* events describe */
    for (;;) {
      struct input_event ev;
      ssize_t n = read(fd, &ev, sizeof ev);
      if (n != (ssize_t)sizeof ev) {
        if (n < 0 && errno == EINTR) continue;
        fprintf(stderr, "[TOUCH] read failed: %s\n", strerror(errno));
        break;
      }
      if (ev.type == EV_ABS) {
        if (ev.code == ABS_MT_SLOT) {
          slot = ev.value;
        } else if (slot == 0) {
          /* only the first contact drives the pointer: a second
           * finger must never teleport it */
          if (ev.code == cal.axis_x) raw_x = ev.value;
          else if (ev.code == cal.axis_y) raw_y = ev.value;
          else if (ev.code == ABS_MT_TRACKING_ID)
            down = ev.value >= 0; /* -1 = lifted; BTN_TOUCH may be absent */
        }
      } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
        down = ev.value;
      } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
        publish(down, raw_x, raw_y, &cal);
        if (dbg) {
          U4TouchState t = u4_touch_snapshot();
          fprintf(stderr, "[TOUCH] down=%d %.0f,%.0f\n", t.down, t.x, t.y);
        }
      }
    }
    close(fd);
    publish(0, raw_x, raw_y, &cal); /* release on device loss */
    sleep(1);
  }
  return NULL;
}
#endif /* __linux__ */

int u4_touch_start(int width, int height) {
  if (!u4_config_bool("input", "touchscreen", 1)) {
    fprintf(stderr, "[TOUCH] disabled by [input] touchscreen = 0\n");
    return 0;
  }
  g_screen_w = width > 0 ? width : 640;
  g_screen_h = height > 0 ? height : 480;
  g_swap_xy = u4_config_bool("input", "touch_swap_xy", 0);
  g_inv_x = u4_config_bool("input", "touch_invert_x", 0);
  g_inv_y = u4_config_bool("input", "touch_invert_y", 0);
#ifdef __linux__
  pthread_t thread;
  int err = pthread_create(&thread, NULL, touch_thread, NULL);
  if (err) {
    fprintf(stderr, "[TOUCH] pthread_create: %s\n", strerror(err));
    return 0;
  }
  pthread_detach(thread);
  fprintf(stderr, "[TOUCH] armed %dx%d swap=%d inv=%d,%d\n", g_screen_w,
          g_screen_h, g_swap_xy, g_inv_x, g_inv_y);
  return 1;
#else
  fprintf(stderr, "[TOUCH] not supported on this host (no evdev)\n");
  return 0;
#endif
}
