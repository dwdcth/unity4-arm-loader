/*
 * android_shim.c -- fake Android NDK for Linux ARM32.
 *
 * Implements enough of android_native_app_glue + the Android NDK surface
 * for a Unity 4.x NativeActivity game library to boot:
 *   - a fake ANativeActivity carrying our fake JNI vm/env
 *   - an input queue fed from SDL (buttons/motion) for the classic
 *     NativeActivity path; the UnityPlayer JNI path (U4_SKIP_ONCREATE=1)
 *     reads input from gamepad_evdev instead and skips this pump
 *   - an ALooper fd table so the game's own glue can register its command
 *     pipe via ALooper_addFd and have ALooper_pollAll wake on it
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <SDL2/SDL.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "android_shim.h"
#include "error.h"
#include "so_util.h"
#include "jni_base.h"
#include "opensles_shim.h"
#include "u4_config.h"
#include "u4_display_policy.h" /* U4_HAVE_SDL2 / u4_display_wants_sdl_video */
#include "u4_paths.h"
#include "util.h"

/* ---- Screen resolution ---- */
extern int sonic_screen_w, sonic_screen_h; /* real resolution (egl_shim) */
#define SCREEN_WIDTH sonic_screen_w
#define SCREEN_HEIGHT sonic_screen_h

/* ---- Input event queue ---- */
#define MAX_INPUT_EVENTS 64

static FakeInputEvent g_input_queue[MAX_INPUT_EVENTS];
static int g_input_head = 0; // next write position
static int g_input_tail = 0; // next read position
static FakeInputEvent *g_current_event = NULL; // event being processed

// Virtual cursor for analog stick -> touch mapping
static float g_cursor_x = 640.0f; /* centered dynamically on first use */
static int g_touch_down = 0; /* virtual "finger" down (A button = tap) */
static float g_cursor_y = 360.0f;

// Last sent joystick axis values (to avoid flooding)
static float g_last_lx = 0, g_last_ly = 0, g_last_rx = 0, g_last_ry = 0;

// SDL gamepad
static SDL_GameController *g_gamecontroller = NULL;
static int unity_player_input;

/* ---- Globals ---- */
static struct android_app g_app;
static ANativeActivity g_activity;
static ANativeActivityCallbacks g_callbacks;
static SDL_Window *g_sdl_window = NULL;

// Fake window handle - we just use a pointer to distinguish it from NULL
static int g_fake_native_window = 1;

// Fake input queue handle
static int g_fake_input_queue = 1;

/* ---- Input event queue helpers ---- */

static int input_queue_count(void) {
  return (g_input_head - g_input_tail + MAX_INPUT_EVENTS) % MAX_INPUT_EVENTS;
}

static int input_queue_push(const FakeInputEvent *ev) {
  int next = (g_input_head + 1) % MAX_INPUT_EVENTS;
  if (next == g_input_tail)
    return 0; // full
  g_input_queue[g_input_head] = *ev;
  g_input_head = next;
  return 1;
}

static FakeInputEvent *input_queue_pop(void) {
  if (g_input_tail == g_input_head)
    return NULL; // empty
  FakeInputEvent *ev = &g_input_queue[g_input_tail];
  g_input_tail = (g_input_tail + 1) % MAX_INPUT_EVENTS;
  return ev;
}

/* ---- Push key event ---- */

#ifndef AINPUT_SOURCE_GAMEPAD
#define AINPUT_SOURCE_GAMEPAD 0x00000401
#endif
#ifndef AINPUT_SOURCE_KEYBOARD
#define AINPUT_SOURCE_KEYBOARD 0x00000101
#endif
#ifndef AINPUT_SOURCE_DPAD
#define AINPUT_SOURCE_DPAD 0x00000201
#endif
static void push_key_event(int action, int keycode) {
  FakeInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = AINPUT_EVENT_TYPE_KEY;
  ev.action = action;
  ev.keycode = keycode;
  /* A gamepad button must report source == 0x501 (AINPUT_SOURCE_GAMEPAD
   * | AINPUT_SOURCE_KEYBOARD) for engine input dispatchers that filter on
   * the exact combined source; keyboard-impl paths want 0x301 (below). */
  ev.source = AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_KEYBOARD; /* 0x501 */
  input_queue_push(&ev);
}

/* Keyboard-path key event: dispatchers keyed on source 0x301
 * (AINPUT_SOURCE_KEYBOARD | AINPUT_SOURCE_DPAD) read these. Dpad goes
 * out as AKEYCODE_DPAD_* (19-22) on this path. */
#define KBD_SOURCE 0x301
static void push_kbd_event(int action, int keycode) {
  FakeInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = AINPUT_EVENT_TYPE_KEY;
  ev.action = action;
  ev.keycode = keycode;
  ev.source = KBD_SOURCE;
  input_queue_push(&ev);
}

/* ---- Push motion (touch) event ---- */

static void push_motion_event(int action, float x, float y) {
  FakeInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = AINPUT_EVENT_TYPE_MOTION;
  ev.action = action;
  ev.source = AINPUT_SOURCE_TOUCHSCREEN;
  ev.x = x;
  ev.y = y;
  ev.pointer_count = 1;
  ev.pointer_id = 0;
  input_queue_push(&ev);
}

/* ---- Push joystick motion event (axis values) ---- */

/* extra axes engine controllers read (beyond X/Y/Z/RZ/HAT in the header) */
#ifndef AMOTION_EVENT_AXIS_GAS
#define AMOTION_EVENT_AXIS_GAS 22
#endif
#ifndef AMOTION_EVENT_AXIS_BRAKE
#define AMOTION_EVENT_AXIS_BRAKE 23
#endif
/* MOTION (axis) events must carry source AINPUT_SOURCE_JOYSTICK — engines
 * that filter on the exact value would ignore axis updates otherwise. */
#define JOY_MOTION_SOURCE 0x01000010

/* Send ONE motion event with every axis the game may read: left stick
 * (0,1), right stick (11,14), dpad HAT (15,16), triggers (GAS22/BRAKE23). */
static void push_joystick_event(float lx, float ly, float rx, float ry,
                                float hatx, float haty, float lt, float rt) {
  FakeInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = AINPUT_EVENT_TYPE_MOTION;
  ev.action = AMOTION_EVENT_ACTION_MOVE;
  ev.source = JOY_MOTION_SOURCE;
  ev.pointer_count = 1;
  ev.axes[AMOTION_EVENT_AXIS_X] = lx;
  ev.axes[AMOTION_EVENT_AXIS_Y] = ly;
  ev.axes[AMOTION_EVENT_AXIS_Z] = rx;
  ev.axes[AMOTION_EVENT_AXIS_RZ] = ry;
  ev.axes[AMOTION_EVENT_AXIS_HAT_X] = hatx;
  ev.axes[AMOTION_EVENT_AXIS_HAT_Y] = haty;
  ev.axes[AMOTION_EVENT_AXIS_BRAKE] = lt; /* L2/LT */
  ev.axes[AMOTION_EVENT_AXIS_GAS]   = rt; /* R2/RT */
  ev.axes[AMOTION_EVENT_AXIS_LTRIGGER] = lt;
  ev.axes[AMOTION_EVENT_AXIS_RTRIGGER] = rt;
  if (getenv("U4_INDBG"))
    fprintf(stderr,"[SEND-MOTION] L(%.2f,%.2f) R(%.2f,%.2f) hat(%.2f,%.2f) lt=%.2f rt=%.2f src=0x%x\n",
            lx,ly,rx,ry,hatx,haty,lt,rt,JOY_MOTION_SOURCE);
  input_queue_push(&ev);
}

/* ---- SDL button -> Android keycode mapping ---- */

static int sdl_button_to_keycode(int sdl_button) {
  switch (sdl_button) {
  case SDL_CONTROLLER_BUTTON_A:
    return AKEYCODE_BUTTON_A;
  case SDL_CONTROLLER_BUTTON_B:
    return AKEYCODE_BUTTON_B;
  case SDL_CONTROLLER_BUTTON_X:
    return AKEYCODE_BUTTON_X;
  case SDL_CONTROLLER_BUTTON_Y:
    return AKEYCODE_BUTTON_Y;
  /* Typical controller_impl mapping: A=96 B=97 X=99 Y=100 L1=102 R1=103
   * L3=106 R3=107 MENU(82)=pause BACK(4)=cancel. Physical START maps to
   * MENU (82); keycode START=108 is not mapped by most games. */
  case SDL_CONTROLLER_BUTTON_START:
    return AKEYCODE_MENU;          /* 82 -> game pause/menu */
  case SDL_CONTROLLER_BUTTON_BACK:
    return AKEYCODE_BACK;          /* 4  -> back/cancel */
  case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
    return AKEYCODE_BUTTON_L1;     /* 102 */
  case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
    return AKEYCODE_BUTTON_R1;     /* 103 */
  case SDL_CONTROLLER_BUTTON_LEFTSTICK:
    return AKEYCODE_BUTTON_THUMBL; /* 106 = L3 */
  case SDL_CONTROLLER_BUTTON_RIGHTSTICK:
    return AKEYCODE_BUTTON_THUMBR; /* 107 = R3 */
  /* DPAD: NOT a keycode — goes out as HAT (axes 15/16) via
   * update_hat_from_dpad. */
  case SDL_CONTROLLER_BUTTON_DPAD_UP:
  case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
  case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
  case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
  default:
    return -1;
  }
}

/* DPAD SDL -> AKEYCODE_DPAD_* (19-22), for the KEYBOARD path. */
static int sdl_dpad_to_akeycode(int sdl_button) {
  switch (sdl_button) {
  case SDL_CONTROLLER_BUTTON_DPAD_UP:    return AKEYCODE_DPAD_UP;
  case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  return AKEYCODE_DPAD_DOWN;
  case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  return AKEYCODE_DPAD_LEFT;
  case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return AKEYCODE_DPAD_RIGHT;
  default: return -1;
  }
}

/* ---- Initialize gamepad ---- */

static void init_gamecontroller(void) {
  if (g_gamecontroller)
    return;
  int num = SDL_NumJoysticks();
  debugPrintf("android_shim: %d joysticks found\n", num);
  for (int i = 0; i < num; i++) {
    if (SDL_IsGameController(i)) {
      g_gamecontroller = SDL_GameControllerOpen(i);
      if (g_gamecontroller) {
        debugPrintf("android_shim: Opened gamepad: %s\n",
                    SDL_GameControllerName(g_gamecontroller));
        return;
      }
    }
  }
}

/* ---- Keyboard exit guarantee: ESC+ENTER (or L/R+ESC handled in the main
 * loop) always quits, on any device, independent of the gamepad core. The
 * immediate _exit(0) avoids the Mali blob deadlock when releasing the GL
 * context during teardown. ---- */
static int g_kb_esc = 0, g_kb_ent = 0;
static void check_exit_hotkey(void) {
  if (g_kb_esc && g_kb_ent) {
    debugPrintf("android_shim: ESC+ENTER (kbd) -> exiting\n");
    _exit(0);
  }
}

/* ---- Process SDL events into input queue ---- */

#define STICK_DEADZONE 8000
#define CURSOR_SPEED 12.0f

static float g_hat_x = 0, g_hat_y = 0;
static float g_last_lt = 0, g_last_rt = 0;
static int g_motion_dirty = 0;

static void update_hat_from_dpad(int button, int down) {
  float v = down ? 1.0f : 0.0f;
  if (button == SDL_CONTROLLER_BUTTON_DPAD_LEFT)  g_hat_x = down ? -v : 0;
  if (button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) g_hat_x = v;
  if (button == SDL_CONTROLLER_BUTTON_DPAD_UP)    g_hat_y = down ? -v : 0;
  if (button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)  g_hat_y = v;
  g_motion_dirty = 1;
}

static void process_sdl_events(void) {
  // Try to open a gamepad if we don't have one yet
  init_gamecontroller();
  check_exit_hotkey();

  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    if (getenv("U4_INDBG")) {
      switch (e.type) {
        case SDL_CONTROLLERBUTTONDOWN: fprintf(stderr,"[SDL] CBTN_DOWN btn=%d\n", e.cbutton.button); break;
        case SDL_CONTROLLERBUTTONUP:   fprintf(stderr,"[SDL] CBTN_UP   btn=%d\n", e.cbutton.button); break;
        case SDL_CONTROLLERAXISMOTION: if (e.caxis.value>8000||e.caxis.value<-8000) fprintf(stderr,"[SDL] CAXIS axis=%d val=%d\n", e.caxis.axis, e.caxis.value); break;
        case SDL_JOYBUTTONDOWN: fprintf(stderr,"[SDL] JBTN_DOWN btn=%d\n", e.jbutton.button); break;
        case SDL_JOYHATMOTION:  fprintf(stderr,"[SDL] JHAT hat=%d val=%d\n", e.jhat.hat, e.jhat.value); break;
        case SDL_JOYAXISMOTION:  if (e.jaxis.value>8000||e.jaxis.value<-8000) fprintf(stderr,"[SDL] JAXIS axis=%d val=%d\n", e.jaxis.axis, e.jaxis.value); break;
        case SDL_KEYDOWN: fprintf(stderr,"[SDL] KEYDOWN scan=%d\n", e.key.keysym.scancode); break;
        default: break;
      }
    }
    switch (e.type) {
    case SDL_QUIT:
      g_app.destroyRequested = 1;
      break;

    case SDL_KEYDOWN:
    case SDL_KEYUP: {
      /* EXIT GUARANTEE: track ESC+ENTER on every key event. */
      if (e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) g_kb_esc = (e.type == SDL_KEYDOWN);
      if (e.key.keysym.scancode == SDL_SCANCODE_RETURN) g_kb_ent = (e.type == SDL_KEYDOWN);
      check_exit_hotkey();
      break;
    }

    case SDL_CONTROLLERBUTTONDOWN: {
      /* virtual touch: A = finger down at cursor (Unity touch UI) */
      if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A) {
        g_touch_down = 1;
        push_motion_event(AMOTION_EVENT_ACTION_DOWN, g_cursor_x, g_cursor_y);
      }
      /* B = Android BACK (cancel/close menus) */
      if (e.cbutton.button == SDL_CONTROLLER_BUTTON_B)
        push_key_event(AKEY_EVENT_ACTION_DOWN, AKEYCODE_BACK);
      /* Y = recentre cursor */
      if (e.cbutton.button == SDL_CONTROLLER_BUTTON_Y) {
        g_cursor_x = SCREEN_WIDTH * 0.5f;
        g_cursor_y = SCREEN_HEIGHT * 0.5f;
        if (g_touch_down)
          push_motion_event(AMOTION_EVENT_ACTION_MOVE, g_cursor_x, g_cursor_y);
      }
      int kc = sdl_button_to_keycode(e.cbutton.button);
      if (kc >= 0) {
        push_key_event(AKEY_EVENT_ACTION_DOWN, kc);
        debugPrintf("android_shim: button DOWN keycode=%d\n", kc);
      }
      // D-pad: HAT (gamepad) + KEYBOARD key event (keyboard-impl paths)
      if (e.cbutton.button >= SDL_CONTROLLER_BUTTON_DPAD_UP &&
          e.cbutton.button <= SDL_CONTROLLER_BUTTON_DPAD_RIGHT) {
        update_hat_from_dpad(e.cbutton.button, 1);
        int dk = sdl_dpad_to_akeycode(e.cbutton.button);
        if (dk >= 0) push_kbd_event(AKEY_EVENT_ACTION_DOWN, dk);
      }
      break;
    }

    case SDL_CONTROLLERBUTTONUP: {
      /* virtual touch: A release = finger up */
      if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A) {
        g_touch_down = 0;
        push_motion_event(AMOTION_EVENT_ACTION_UP, g_cursor_x, g_cursor_y);
      }
      if (e.cbutton.button == SDL_CONTROLLER_BUTTON_B)
        push_key_event(AKEY_EVENT_ACTION_UP, AKEYCODE_BACK);
      int kc = sdl_button_to_keycode(e.cbutton.button);
      if (kc >= 0) {
        push_key_event(AKEY_EVENT_ACTION_UP, kc);
      }
      if (e.cbutton.button >= SDL_CONTROLLER_BUTTON_DPAD_UP &&
          e.cbutton.button <= SDL_CONTROLLER_BUTTON_DPAD_RIGHT) {
        update_hat_from_dpad(e.cbutton.button, 0);
        int dk = sdl_dpad_to_akeycode(e.cbutton.button);
        if (dk >= 0) push_kbd_event(AKEY_EVENT_ACTION_UP, dk);
      }
      break;
    }

    case SDL_CONTROLLERDEVICEADDED:
      debugPrintf("android_shim: Controller added: %d\n", e.cdevice.which);
      init_gamecontroller();
      break;

    case SDL_CONTROLLERDEVICEREMOVED:
      debugPrintf("android_shim: Controller removed\n");
      if (g_gamecontroller) {
        SDL_GameControllerClose(g_gamecontroller);
        g_gamecontroller = NULL;
      }
      break;

    /* real mouse passthrough — exact coordinates; the go-to tool for
     * bring-up debugging before gamepad tuning (also drives the virtual
     * finger so the game sees a coherent single touch stream). */
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
      int dn = (e.type == SDL_MOUSEBUTTONDOWN);
      if (e.button.button == SDL_BUTTON_LEFT) {
        g_cursor_x = e.button.x;
        g_cursor_y = e.button.y;
        g_touch_down = dn;
        push_motion_event(dn ? AMOTION_EVENT_ACTION_DOWN : AMOTION_EVENT_ACTION_UP,
                          g_cursor_x, g_cursor_y);
      }
      break;
    }
    case SDL_MOUSEMOTION:
      /* hover just moves the cursor; drag (button held) emits MOVE events */
      g_cursor_x = e.motion.x;
      g_cursor_y = e.motion.y;
      if (e.motion.state & SDL_BUTTON_LMASK)
        push_motion_event(AMOTION_EVENT_ACTION_MOVE, g_cursor_x, g_cursor_y);
      break;

    default:
      break;
    }
  }

  // Send analog stick values as joystick motion events
  if (g_gamecontroller) {
    int raw_lx = SDL_GameControllerGetAxis(g_gamecontroller,
                                            SDL_CONTROLLER_AXIS_LEFTX);
    int raw_ly = SDL_GameControllerGetAxis(g_gamecontroller,
                                            SDL_CONTROLLER_AXIS_LEFTY);
    int raw_rx = SDL_GameControllerGetAxis(g_gamecontroller,
                                            SDL_CONTROLLER_AXIS_RIGHTX);
    int raw_ry = SDL_GameControllerGetAxis(g_gamecontroller,
                                            SDL_CONTROLLER_AXIS_RIGHTY);

    // Apply deadzone
    float lx = 0, ly = 0, rx = 0, ry = 0;
    if (raw_lx > STICK_DEADZONE || raw_lx < -STICK_DEADZONE)
      lx = (float)raw_lx / 32767.0f;
    if (raw_ly > STICK_DEADZONE || raw_ly < -STICK_DEADZONE)
      ly = (float)raw_ly / 32767.0f;
    if (raw_rx > STICK_DEADZONE || raw_rx < -STICK_DEADZONE)
      rx = (float)raw_rx / 32767.0f;
    if (raw_ry > STICK_DEADZONE || raw_ry < -STICK_DEADZONE)
      ry = (float)raw_ry / 32767.0f;

    // Triggers
    float lt = (float)SDL_GameControllerGetAxis(
                   g_gamecontroller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) /
               32767.0f;
    float rt = (float)SDL_GameControllerGetAxis(
                   g_gamecontroller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) /
               32767.0f;

    /* Left stick -> HAT digital (axes 15/16) = the same path as the dpad.
     * Dpad has priority; when released, the stick takes over at a 0.5
     * threshold. */
    float stick_hx = (lx > 0.5f) ? 1.0f : (lx < -0.5f) ? -1.0f : 0.0f;
    float stick_hy = (ly > 0.5f) ? 1.0f : (ly < -0.5f) ? -1.0f : 0.0f;
    float hx = (g_hat_x != 0.0f) ? g_hat_x : stick_hx;
    float hy = (g_hat_y != 0.0f) ? g_hat_y : stick_hy;

    // Send joystick event only when values change (incl. the effective HAT)
    static float g_last_hx = 0, g_last_hy = 0;
    if (lx != g_last_lx || ly != g_last_ly ||
        rx != g_last_rx || ry != g_last_ry ||
        lt != g_last_lt || rt != g_last_rt ||
        hx != g_last_hx || hy != g_last_hy || g_motion_dirty) {
      push_joystick_event(lx, ly, rx, ry, hx, hy, lt, rt);
      g_last_lx = lx;
      g_last_ly = ly;
      g_last_rx = rx;
      g_last_ry = ry;
      g_last_lt = lt;
      g_last_rt = rt;
      g_last_hx = hx;
      g_last_hy = hy;
      g_motion_dirty = 0;
    }

    // Also update the virtual cursor for touch simulation: left stick
    // moves the cursor (analog speed); right stick moves it too (faster)
    // as a spare pointer. While the virtual finger is down (A held) the
    // movement is emitted as AMOTION_EVENT_ACTION_MOVE = drag.
    {
      float dx = lx * CURSOR_SPEED + rx * CURSOR_SPEED * 1.6f;
      float dy = ly * CURSOR_SPEED + ry * CURSOR_SPEED * 1.6f;
      if (dx != 0 || dy != 0) {
        g_cursor_x += dx;
        g_cursor_y += dy;
        if (g_cursor_x < 0)
          g_cursor_x = 0;
        if (g_cursor_x >= SCREEN_WIDTH)
          g_cursor_x = SCREEN_WIDTH - 1;
        if (g_cursor_y < 0)
          g_cursor_y = 0;
        if (g_cursor_y >= SCREEN_HEIGHT)
          g_cursor_y = SCREEN_HEIGHT - 1;
        if (g_touch_down)
          push_motion_event(AMOTION_EVENT_ACTION_MOVE, g_cursor_x, g_cursor_y);
      }
    }
  }
}

/* ---- ALooper ---- */

ALooper *ALooper_prepare(int opts) {
  (void)opts;
  static int fake_looper;
  return (ALooper *)&fake_looper;
}

/* fd-table so Unity's own native_app_glue can register its command pipe
 * via ALooper_addFd and have ALooper_pollAll wake on IT (the classic
 * glue contract), instead of only our g_app pipe. */
#define MAX_LOOPER_FDS 8
static struct { int fd; int ident; void *data; } g_lo_fds[MAX_LOOPER_FDS];
static int g_lo_n = 0;

void ALooper_addFd(void *looper, int fd, int ident, int events,
                   void *callback, void *data) {
  (void)looper;
  (void)events;
  if (callback) {
    debugPrintf("ALooper_addFd: callback-mode unsupported (fd=%d)\n", fd);
    return;
  }
  for (int i = 0; i < g_lo_n; i++) {
    if (g_lo_fds[i].fd == fd) {
      g_lo_fds[i].ident = ident;
      g_lo_fds[i].data = data;
      return;
    }
  }
  if (g_lo_n < MAX_LOOPER_FDS) {
    g_lo_fds[g_lo_n].fd = fd;
    g_lo_fds[g_lo_n].ident = ident;
    g_lo_fds[g_lo_n].data = data;
    g_lo_n++;
    debugPrintf("ALooper_addFd: registered fd=%d ident=%d data=%p\n", fd, ident, data);
  } else {
    debugPrintf("ALooper_addFd: table full, ignoring fd=%d\n", fd);
  }
}

void ALooper_removeFd(void *looper, int fd) {
  (void)looper;
  for (int i = 0; i < g_lo_n; i++) {
    if (g_lo_fds[i].fd == fd) {
      g_lo_fds[i] = g_lo_fds[--g_lo_n];
      return;
    }
  }
}

int ALooper_pollAll(int timeoutMillis, int *outFd, int *outEvents,
                    void **outData) {
  (void)outFd;
  (void)outEvents;

  // Fire pending audio callbacks first (before any blocking)
  opensles_shim_pump_callbacks();

  // Poll every fd registered by the game's glue (Unity registers its own
  // cmd pipe with ALooper_addFd). Our g_app pipe is not special.
  struct pollfd pfds[MAX_LOOPER_FDS];
  int map[MAX_LOOPER_FDS];
  int nfds = 0;
  for (int i = 0; i < g_lo_n && nfds < MAX_LOOPER_FDS; i++) {
    pfds[nfds].fd = g_lo_fds[i].fd;
    pfds[nfds].events = POLLIN;
    pfds[nfds].revents = 0;
    map[nfds] = i;
    nfds++;
  }

  // Cap poll timeout to 5ms to keep audio flowing
  int timeout = timeoutMillis;
  if (timeout < 0 || timeout > 5)
    timeout = 5;

  if (nfds > 0) {
    int ret = poll(pfds, nfds, timeout);
    if (ret > 0) {
      for (int i = 0; i < nfds; i++) {
        if (pfds[i].revents & POLLIN) {
          if (outData)
            *outData = g_lo_fds[map[i]].data;
          return g_lo_fds[map[i]].ident;
        }
      }
    }
  } else {
    usleep(timeout * 1000);
  }

  /* UnityPlayer consumes gamepad_evdev snapshots on its render frames and
   * never drains the NativeActivity input source. Returning LOOPER_ID_INPUT
   * for that source repeatedly keeps Unity inside its poll loop after one
   * move. */
  if (unity_player_input) {
    opensles_shim_pump_callbacks();
    return -1;
  }

  // Only poll SDL when input queue is empty (avoids flooding)
  if (input_queue_count() == 0) {
    process_sdl_events();
  }

  // If there are input events queued, return LOOPER_ID_INPUT
  if (input_queue_count() > 0) {
    if (outData)
      *outData = &g_app.inputPollSource;
    return LOOPER_ID_INPUT;
  }

  // Fire audio callbacks again after poll
  opensles_shim_pump_callbacks();

  return -1; // no events
}

/* ---- AInputQueue ---- */

void AInputQueue_attachLooper(void *queue, void *looper, int ident,
                              void *callback, void *data) {
  (void)queue;
  (void)looper;
  (void)ident;
  (void)callback;
  (void)data;
}

void AInputQueue_detachLooper(void *queue) { (void)queue; }

int AInputQueue_getEvent(void *queue, AInputEvent **outEvent) {
  (void)queue;
  FakeInputEvent *ev = input_queue_pop();
  if (!ev) {
    if (outEvent)
      *outEvent = NULL;
    return -1; // no events
  }
  g_current_event = ev;
  if (outEvent)
    *outEvent = (AInputEvent *)ev;
  return 0; // success
}

int AInputQueue_preDispatchEvent(void *queue, void *event) {
  (void)queue;
  (void)event;
  return 0; // don't consume
}

void AInputQueue_finishEvent(void *queue, void *event, int handled) {
  (void)queue;
  (void)event;
  (void)handled;
  g_current_event = NULL;
}

/* ---- AInputEvent getters ---- */

int AInputEvent_getType(void *event) {
  if (!event)
    return 0;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  return ev->type;
}

int AKeyEvent_getAction(void *event) {
  if (!event)
    return 0;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  return ev->action;
}

int AKeyEvent_getKeyCode(void *event) {
  if (!event)
    return 0;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  { static int z=0; if (getenv("U4_INLOG") && z<40){fprintf(stderr,"[Q] getKeyCode->%d\n",ev->keycode);z++;} }
  return ev->keycode;
}

float AMotionEvent_getX(void *event, int pointerIndex) {
  (void)pointerIndex;
  if (!event)
    return 0.0f;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  return ev->x;
}

float AMotionEvent_getY(void *event, int pointerIndex) {
  (void)pointerIndex;
  if (!event)
    return 0.0f;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  return ev->y;
}

int AMotionEvent_getAction(void *event) {
  if (!event)
    return 0;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  return ev->action;
}

int AMotionEvent_getPointerCount(void *event) {
  if (!event)
    return 0;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  return ev->pointer_count;
}

int AMotionEvent_getPointerId(void *event, int pointerIndex) {
  (void)pointerIndex;
  if (!event)
    return 0;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  return ev->pointer_id;
}

/* PCS("aapcs") = SOFTFP: the game is softfp and expects the float RETURN
 * in r0; without this the (hardfp) function returns in s0/VFP and the game
 * reads garbage from r0 -> axes/triggers/hat with random values. */
__attribute__((pcs("aapcs")))
float AMotionEvent_getAxisValue(void *event, int axis, int pointerIndex) {
  (void)pointerIndex;
  if (!event)
    return 0.0f;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  if (axis >= 0 && axis < AMOTION_EVENT_AXIS_MAX)
    return ev->axes[axis];
  return 0.0f;
}

int AInputEvent_getSource(void *event) {
  if (!event)
    return 0;
  FakeInputEvent *ev = (FakeInputEvent *)event;
  { static int z=0; if (getenv("U4_INLOG") && z<40){fprintf(stderr,"[Q] getSource->0x%x\n",ev->source);z++;} }
  return ev->source;
}

/* ---- AConfiguration stubs ---- */

static int g_fake_config = 0;

AConfiguration *AConfiguration_new(void) {
  return (AConfiguration *)&g_fake_config;
}

void AConfiguration_delete(void *config) { (void)config; }

void AConfiguration_fromAssetManager(void *config, void *assetManager) {
  (void)config;
  (void)assetManager;
}

void AConfiguration_setLocale(void *config, const char *locale) {
  (void)config;
  (void)locale;
}

int AConfiguration_getLanguage(void *config, char *outLanguage) {
  (void)config;
  if (outLanguage) {
    outLanguage[0] = 'e';
    outLanguage[1] = 'n';
  }
  return 2;
}

int AConfiguration_getCountry(void *config, char *outCountry) {
  (void)config;
  if (outCountry) {
    outCountry[0] = 'U';
    outCountry[1] = 'S';
  }
  return 2;
}

int AConfiguration_getDensity(void *config) {
  (void)config;
  return 240; // ACONFIGURATION_DENSITY_HIGH (hdpi)
}

int AConfiguration_getOrientation(void *config) {
  (void)config;
  return 2; // ACONFIGURATION_ORIENTATION_LAND
}

void AConfiguration_setOrientation(void *config, int orientation) {
  (void)config;
  (void)orientation;
}

int AConfiguration_getScreenSize(void *config) {
  (void)config;
  return 3; // ACONFIGURATION_SCREENSIZE_LARGE
}

/* ---- ASensorManager stubs ---- */

ASensorManager *ASensorManager_getInstance(void) {
  static int fake_sensor_mgr;
  return (ASensorManager *)&fake_sensor_mgr;
}

void *ASensorManager_getDefaultSensor(void *manager, int type) {
  (void)manager;
  (void)type;
  return NULL;
}

ASensorEventQueue *ASensorManager_createEventQueue(void *manager,
                                                    void *looper, int ident,
                                                    void *callback,
                                                    void *data) {
  (void)manager;
  (void)looper;
  (void)ident;
  (void)callback;
  (void)data;
  static int fake_event_queue;
  return (ASensorEventQueue *)&fake_event_queue;
}

int ASensorEventQueue_enableSensor(void *queue, void *sensor) {
  (void)queue;
  (void)sensor;
  return 0;
}

int ASensorEventQueue_setEventRate(void *queue, void *sensor,
                                   int32_t usec) {
  (void)queue;
  (void)sensor;
  (void)usec;
  return 0;
}

/* ---- ANativeActivity stubs ---- */

void ANativeActivity_finish(void *activity) {
  (void)activity;
  debugPrintf("ANativeActivity_finish called\n");
  g_app.destroyRequested = 1;
}

/* ---- android_app command processing (GameActivity glue) ----
 * A game's STATIC glue may export android_app_pre_exec_cmd/post_exec_cmd:
 * pre_exec(INIT_WINDOW) makes window=pendingWindow, broadcasts the cond
 * and sets the flag (app+92) that android_main's loop waits on. Resolved
 * in android_shim_init. */
void (*g_app_pre_exec_cmd)(struct android_app *, int) = NULL;
void (*g_app_post_exec_cmd)(struct android_app *, int) = NULL;

static void process_cmd(struct android_app *app,
                        struct android_poll_source *source) {
  (void)source;
  int8_t cmd;
  if (read(app->msgread, &cmd, sizeof(cmd)) == sizeof(cmd)) {
    debugPrintf("android_shim: process_cmd cmd=%d\n", (int)cmd);
    if (g_app_pre_exec_cmd) g_app_pre_exec_cmd(app, cmd);
    if (app->onAppCmd) app->onAppCmd(app, cmd);
    if (g_app_post_exec_cmd) g_app_post_exec_cmd(app, cmd);
  }
}

/* ---- Input processing (called by game via inputPollSource.process) ---- */

static void process_input(struct android_app *app,
                          struct android_poll_source *source) {
  (void)source;
  AInputEvent *event = NULL;
  while (AInputQueue_getEvent(app->inputQueue, &event) >= 0) {
    if (AInputQueue_preDispatchEvent(app->inputQueue, event))
      continue;
    int handled = 0;
    FakeInputEvent *fe = (FakeInputEvent *)event;
    if (app->onInputEvent) {
      handled = app->onInputEvent(app, event);
      static int z = 0;
      if (z < 20) { /* one-shot diag: confirms delivery to the game */
        fprintf(stderr, "[INPUT] %s act=%d kc=%d xy=%.0f,%.0f handled=%d\n",
                fe->type==AINPUT_EVENT_TYPE_KEY?"KEY":"MOTION", fe->action,
                fe->keycode, fe->x, fe->y, handled); z++;
      }
    } else {
      static int zn = 0; if (zn++ < 3) fprintf(stderr, "[INPUT] app->onInputEvent NULL!\n");
    }
    AInputQueue_finishEvent(app->inputQueue, event, handled);
  }
}

int u4_skip_oncreate(void) {
  const char *v = getenv("U4_SKIP_ONCREATE");
  if (v && *v)
    return !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 ||
             strcasecmp(v, "no") == 0 || strcasecmp(v, "off") == 0);
  return u4_config_bool("game", "skip_oncreate", 1);
}

/* ---- Public API ---- */

struct android_app *android_shim_init(void) {
  debugPrintf("android_shim: Initializing fake Android environment\n");

  memset(&g_app, 0, sizeof(g_app));
  memset(&g_activity, 0, sizeof(g_activity));
  memset(&g_callbacks, 0, sizeof(g_callbacks));

  // Create command pipe
  int pipefd[2];
  if (pipe(pipefd) != 0) {
    fatal_error("android_shim: Failed to create pipe");
  }
  g_app.msgread = pipefd[0];
  g_app.msgwrite = pipefd[1];

  // Setup JNI
  void *fake_vm = NULL;
  void *fake_env = NULL;
  jni_shim_init(&fake_vm, &fake_env);

  // Setup activity
  g_activity.callbacks = &g_callbacks;
  g_activity.vm = fake_vm;
  g_activity.env = fake_env;
  g_activity.sdkVersion = 24; // Android 7.0
  /* save-dir isolation: the app-data fields Unity reads for its
   * writable paths point at [paths] save_dir when configured; unset
   * keeps the historical ./gamedata default (g_save_dir is static and
   * outlives the activity). */
  const char *sd = u4_paths_save_dir();
  g_activity.internalDataPath = sd[0] ? sd : "./gamedata";
  g_activity.externalDataPath = sd[0] ? sd : "./gamedata";
  g_activity.obbPath = ".";

  // Setup app
  g_app.activity = &g_activity;
  g_app.config = AConfiguration_new();
  g_app.looper = ALooper_prepare(0);
  // GameActivity: the glue copies pendingWindow -> window on APP_CMD_INIT_WINDOW.
  g_app.pendingWindow = (ANativeWindow *)&g_fake_native_window;
  g_app.window = (ANativeWindow *)&g_fake_native_window;
  g_app.inputQueue = (AInputQueue *)&g_fake_input_queue;

  // Resolve the glue's helper exports if the game ships a GameActivity
  // glue (Unity's native_app_glue is self-contained; these stay NULL).
  extern void (*g_app_pre_exec_cmd)(struct android_app *, int);
  extern void (*g_app_post_exec_cmd)(struct android_app *, int);
  g_app_pre_exec_cmd  = (void (*)(struct android_app *, int))so_find_addr_safe("android_app_pre_exec_cmd");
  g_app_post_exec_cmd = (void (*)(struct android_app *, int))so_find_addr_safe("android_app_post_exec_cmd");
  debugPrintf("android_shim: glue pre_exec=%p post_exec=%p\n",
              (void *)g_app_pre_exec_cmd, (void *)g_app_post_exec_cmd);

  // Command poll source
  g_app.cmdPollSource.id = LOOPER_ID_MAIN;
  g_app.cmdPollSource.app = &g_app;
  g_app.cmdPollSource.process = process_cmd;

  // Input poll source
  g_app.inputPollSource.id = LOOPER_ID_INPUT;
  g_app.inputPollSource.app = &g_app;
  g_app.inputPollSource.process = process_input;

  // Initialize SDL. Video only when an SDL2 backend may drive it: with a
  // native-first plan (kmsdrm / dmabuf-ipc) we skip SDL_INIT_VIDEO — the
  // DMA-BUF IPC path then runs with zero Wayland/X11, and if the native
  // backend fails the egl_shim fallback raises the video subsystem itself.
  unity_player_input = u4_skip_oncreate();
  Uint32 flags = SDL_INIT_AUDIO;
#if U4_HAVE_SDL2
  if (u4_display_wants_sdl_video())
    flags |= SDL_INIT_VIDEO;
#endif
  if (!unity_player_input) flags |= SDL_INIT_GAMECONTROLLER;
  if (SDL_Init(flags) < 0) {
    fatal_error("android_shim: SDL_Init failed: %s\n", SDL_GetError());
  }
  debugPrintf("android_shim: SDL initialized\n");

  if (!unity_player_input) init_gamecontroller();

  debugPrintf("android_shim: Fake android_app ready at %p\n", &g_app);
  return &g_app;
}

void android_shim_send_cmd(struct android_app *app, int8_t cmd) {
  if (write(app->msgwrite, &cmd, sizeof(cmd)) != sizeof(cmd)) {
    debugPrintf("android_shim: Failed to write command %d\n", cmd);
  }
}

ANativeWindow *android_shim_get_window(void) {
  return (ANativeWindow *)&g_fake_native_window;
}

/* expose the fake activity so the driver can invoke the callbacks
 * Unity's ANativeActivity_onCreate registers on it. */
ANativeActivity *android_shim_get_activity(void) {
  return &g_activity;
}

/* show/center the virtual cursor once the window exists */
void android_shim_center_cursor(void) {
#if U4_HAVE_SDL2
  if (u4_display_wants_sdl_video())
    SDL_ShowCursor(SDL_ENABLE);
#endif
  g_cursor_x = SCREEN_WIDTH * 0.5f;
  g_cursor_y = SCREEN_HEIGHT * 0.5f;
}

/* access the fake android_app without re-running init (used by the
 * Unity glue shim _Z29ANativeActivity_getInputQueuev) */
struct android_app *g_app_pub(void) {
  return &g_app;
}

void android_shim_cleanup(void) {
  debugPrintf("android_shim: Cleaning up\n");
  if (g_app.msgread >= 0)
    close(g_app.msgread);
  if (g_app.msgwrite >= 0)
    close(g_app.msgwrite);

  if (g_gamecontroller) {
    SDL_GameControllerClose(g_gamecontroller);
    g_gamecontroller = NULL;
  }

  if (g_sdl_window) {
    SDL_DestroyWindow(g_sdl_window);
    g_sdl_window = NULL;
  }
  SDL_Quit();
}
