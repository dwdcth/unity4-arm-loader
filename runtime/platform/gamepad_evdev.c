/* X35S input for the UnityPlayer loop. The pad thread never calls SDL. */
#include "gamepad_evdev.h"
#include "u4_plugin.h"
#include "../config/u4_config.h"
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int screen_w, screen_h;
static pthread_mutex_t pad_lock = PTHREAD_MUTEX_INITIALIZER;
static U4PadState shared_pad;

/* written by unity_main's main-thread input poll; read here every tick */
volatile int u4_dpad_cam_active = 0;

U4PadState u4_pad_snapshot(void) {
  pthread_mutex_lock(&pad_lock);
  U4PadState pad = shared_pad;
  pthread_mutex_unlock(&pad_lock);
  return pad;
}

/* state machine: pad_frame.c */



static int has_axis(int fd, int code) {
  struct input_absinfo a;
  return ioctl(fd, EVIOCGABS(code), &a) == 0 && a.maximum > a.minimum;
}

typedef struct {
  int rx, ry;
} RightStick;

static int open_pad(RightStick *right) {
  glob_t nodes = {0};
  int fd = -1;
  if (glob("/dev/input/event*", 0, NULL, &nodes) == 0) {
    for (size_t i = 0; i < nodes.gl_pathc; ++i) {
      const char *path = nodes.gl_pathv[i];
      int f = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      if (f < 0) continue;
      char name[128] = {0};
      if (ioctl(f, EVIOCGNAME(sizeof name), name) < 0 ||
          !(strcasestr(name, "retrogame") || strcasestr(name, "joypad") ||
            strcasestr(name, "gamepad")) ||
          !has_axis(f, ABS_X) || !has_axis(f, ABS_Y)) {
        close(f);
        continue;
      }
      /* Prefer the built-in controller if a USB gamepad is also present. */
      int builtin = strcasestr(name, "retrogame") != NULL;
      if (fd >= 0 && !builtin) {
        close(f);
        continue;
      }
      if (fd >= 0) close(fd);
      fd = f;
      right->rx = right->ry = -1;
      if (has_axis(fd, ABS_RX) && has_axis(fd, ABS_RY)) {
        right->rx = ABS_RX;
        right->ry = ABS_RY;
      } else if (has_axis(fd, ABS_Z) && has_axis(fd, ABS_RZ)) {
        right->rx = ABS_Z;
        right->ry = ABS_RZ;
      }
      fprintf(stderr, "[EVDEV] %s %s left=%d,%d right=%d,%d\n",
              path, name, ABS_X, ABS_Y, right->rx, right->ry);
      if (builtin) break;
    }
  }
  globfree(&nodes);
  return fd;
}

/* EVIOCGABS and EVIOCGKEY read current kernel state even when the event
 * stream is grabbed by a frontend. Each axis supplies its own calibration. */
static int sample_axis(int fd, int code, float *value) {
  *value = 0;
  if (code < 0) return 0;
  struct input_absinfo a;
  if (ioctl(fd, EVIOCGABS(code), &a) < 0) return -1;
  float radius = ((float)a.maximum - a.minimum) * 0.5f;
  if (radius <= 0) return 0;
  float offset = (float)a.value - (a.minimum + radius);
  if (fabsf(offset) > fmaxf(a.flat, radius * 0.13f))
    *value = fmaxf(-1, fminf(1, offset / radius));
  return 0;
}

static int key_down(const unsigned char *bits, int key) {
  return (bits[key / 8] >> (key % 8)) & 1;
}

static void set_button(U4PadState *pad, int action, int down) {
  if (down && !pad->down[action]) ++pad->press[action];
  pad->down[action] = down;
}

static void move_pad(U4PadState *pad, float dx, float dy,
                     const unsigned char *keys, int swap_ab) {
  /* 8 ms per sample, L2 slows the cursor for small UI and tile targets. */
  float step = key_down(keys, BTN_TL2) ? 1.12f : 5.6f;
  pad->x = fmaxf(0, fminf(screen_w - 1, pad->x + step * dx));
  pad->y = fmaxf(0, fminf(screen_h - 1, pad->y + step * dy));
  if (key_down(keys, BTN_THUMBR)) {
    pad->x = screen_w * 0.5f;
    pad->y = screen_h * 0.5f;
  }
  /* Built-in retrogame_joypad uses the EmulationStation layout: A is
   * button 1 (east), B is button 0 (south). R2 leaves the thumb free. */
  int down = key_down(keys, swap_ab ? BTN_SOUTH : BTN_EAST) || key_down(keys, BTN_TR2);
  if (down && !pad->down[U4_CLICK]) {
    pad->press_x = pad->x;
    pad->press_y = pad->y;
  } else if (!down && pad->down[U4_CLICK]) {
    pad->release_x = pad->x;
    pad->release_y = pad->y;
  }
  set_button(pad, U4_CLICK, down);
  set_button(pad, U4_CANCEL, key_down(keys, swap_ab ? BTN_EAST : BTN_SOUTH));
  set_button(pad, U4_SKILL1, key_down(keys, BTN_NORTH));
  set_button(pad, U4_SKILL2, key_down(keys, BTN_WEST));
  set_button(pad, U4_SKILL3, key_down(keys, BTN_TR));
  set_button(pad, U4_NEXT, key_down(keys, BTN_TL));
  pthread_mutex_lock(&pad_lock);
  shared_pad = *pad;
  pthread_mutex_unlock(&pad_lock);
}

static void *pad_thread(void *unused) {
  (void)unused;
  U4PadState pad = u4_pad_snapshot();
  RightStick right;
  int fd = -1, waiting = 0;
  unsigned samples = 0;
  const char *debug = getenv("U4_INDBG");
  int trace = debug && atoi(debug) != 0;
  const char *swap = getenv("U4_SWAP_AB");
  int swap_ab = swap ? (atoi(swap) != 0)
                     : (u4_config_bool("input", "swap_ab", 0) != 0);
  int seen_left = 0, seen_right = 0;
  for (;;) {
    if (fd < 0) {
      fd = open_pad(&right);
      if (fd < 0) {
        if (!waiting) fprintf(stderr, "[EVDEV] waiting for joypad under /dev/input\n");
        waiting = 1;
        sleep(1);
        continue;
      }
      waiting = seen_left = seen_right = 0;
    }
    unsigned char keys[(KEY_CNT + 7) / 8] = {0};
    float lx, ly, rx, ry;
    if (ioctl(fd, EVIOCGKEY(sizeof keys), keys) < 0 ||
        sample_axis(fd, ABS_X, &lx) < 0 || sample_axis(fd, ABS_Y, &ly) < 0 ||
        sample_axis(fd, right.rx, &rx) < 0 || sample_axis(fd, right.ry, &ry) < 0) {
      if (errno == EINTR) continue;
      fprintf(stderr, "[EVDEV] sample failed: %s\n", strerror(errno));
      close(fd);
      fd = -1;
      memset(keys, 0, sizeof keys);
      move_pad(&pad, 0, 0, keys, swap_ab);
      sleep(1);
      continue;
    }
    /* SELECT+START exits either when SELECT is held >= ~80ms before START
     * is pressed, OR when both buttons are held simultaneously >= ~280ms
     * regardless of press order. A quick single START press (even with a
     * brief firmware SELECT co-report) opens the menu and never exits. */
    static U4PadCombo combo = {0};
    static int msg_i = -1;
    int act = u4_pad_combo_tick(&combo, key_down(keys, BTN_SELECT),
                                key_down(keys, BTN_START));
    if (act == U4_COMBO_EXIT) {
      fprintf(stderr, "[EVDEV] SELECT+START (sel=%dms both=%dms) -> exit\n",
              combo.select_ticks * 8, combo.both_held_ticks * 8);
      fflush(stderr);
      _exit(0);
    } else if (act == U4_COMBO_MENU) {
      msg_i = 0; /* Start alone = the menu below */
    }
    /* round-303: Start alone = menu - pop the settings/save panel through
     * the /dev/shm/u4_msg UnitySendMessage channel. HideJoyStick first
     * so the tutorial guide mask cannot eat the panel clicks. The loader's
     * frame pump consumes one message per frame, so each write waits for
     * the file to vanish before posting the next. */
    if (msg_i >= 0 && access("/dev/shm/u4_msg", F_OK) != 0) {
      const char *msg = u4_plugin_impl.menu_message
                            ? u4_plugin_impl.menu_message(msg_i) : NULL;
      if (msg) {
        FILE *f = fopen("/dev/shm/u4_msg", "w");
        if (f) {
          fputs(msg, f);
          fclose(f);
          fprintf(stderr, "[PAD] Start -> %s\n", msg);
        }
        msg_i++;
      } else {
        msg_i = -1;
      }
    }
    /* round-303: B's down-edge also injects Esc (Unity KeyCode 27) through
     * the key pump — the game's cancel paths (battle targeting via
     * UINGUI.Update's GetKey(Escape)) key off Esc, which the right-click
     * channel alone never reaches. Both channels firing is harmless. */
    static int b_prev = 0;
    int b_now = key_down(keys, swap_ab ? BTN_EAST : BTN_SOUTH);
    if (b_now && !b_prev && u4_plugin_impl.on_cancel_press) {
      int kc = 0;
      const char *msg = NULL;
      u4_plugin_impl.on_cancel_press(&kc, &msg);
      if (kc > 0) {
        FILE *kf = fopen("/dev/shm/u4_key", "w");
        if (kf) {
          fprintf(kf, "%d", kc);
          fclose(kf);
          fprintf(stderr, "[PAD] B -> key(%d)\n", kc);
        }
      }
      if (msg && access("/dev/shm/u4_msg", F_OK) == 0) { /* busy: skip */ }
      else if (msg) {
        FILE *mf = fopen("/dev/shm/u4_msg", "w");
        if (mf) {
          fputs(msg, mf);
          fclose(mf);
          fprintf(stderr, "[PAD] B -> %s\n", msg);
        }
      }
    }
    (b_prev = b_now);
    int hat_x = key_down(keys, BTN_DPAD_RIGHT) - key_down(keys, BTN_DPAD_LEFT);
    int hat_y = key_down(keys, BTN_DPAD_DOWN) - key_down(keys, BTN_DPAD_UP);
    pad.hat_x = hat_x;
    pad.hat_y = hat_y;
    pad.stick_lx = lx;
    pad.stick_ly = ly;
    /* round-303 scheme: in walk mode (town) the left stick and dpad feed the
     * synthesized virtual-joystick drag in the render pump; the cursor tracks the
     * right stick alone. Under dpad-camera the hat stays with the camera, so the
     * cursor follows left + boosted right stick. Elsewhere the legacy mix
     * applies. Policy lives in u4_pad_cursor_mix (host-testable). */
    float cur_x, cur_y;
    u4_pad_cursor_mix(u4_walk_now, u4_dpad_cam_active, hat_x, hat_y,
                      lx, ly, rx, ry, &cur_x, &cur_y);
    move_pad(&pad, cur_x, cur_y, keys, swap_ab);
    ++samples;
    if ((!seen_left && (lx || ly)) || (!seen_right && (rx || ry)) ||
        (trace && samples % 125 == 0))
      fprintf(stderr, "[EVDEV] left=%.2f,%.2f right=%.2f,%.2f cursor=%.0f,%.0f A=%d B=%d presses=%u\n",
              lx, ly, rx, ry, pad.x, pad.y, pad.down[U4_CLICK], pad.down[U4_CANCEL],
              pad.press[U4_CLICK]);
    seen_left |= lx || ly;
    seen_right |= rx || ry;
    usleep(8000);
  }
  return NULL;
}

void u4_pad_start(int width, int height) {
  screen_w = width;
  screen_h = height;
  pthread_mutex_lock(&pad_lock);
  shared_pad.x = width * 0.5f;
  shared_pad.y = height * 0.5f;
  pthread_mutex_unlock(&pad_lock);
  pthread_t thread;
  int err = pthread_create(&thread, NULL, pad_thread, NULL);
  if (err) fprintf(stderr, "[EVDEV] pthread_create: %s\n", strerror(err));
  else pthread_detach(thread);
}
