/*
 * unity_main.c -- generic Unity 4.x (armeabi-v7a) so-loader driver.
 *
 * Drives a multi-library Unity 4.x NativeActivity game:
 *
 *   libmono.so -> libunity.so -> libmain.so (exports ANativeActivity_onCreate)
 *
 * Driver flow:
 *   1. load game.ini (u4_config) and the fake android environment
 *      (activity / JNI / config / input queue)
 *   2. load the three libraries with so_util, chaining symbol snapshots
 *      so each library resolves its dependencies against the previously
 *      loaded ones
 *   3. pre-run the JNI_OnLoad chain, call ANativeActivity_onCreate (or,
 *      with U4_SKIP_ONCREATE=1, drive the UnityPlayer JNI lifecycle
 *      directly: nativeFile -> initJni -> nativeInitWWW ->
 *      nativeRecreateGfxState -> nativeResize -> nativeSetDefaultDisplay
 *      -> nativeResume -> nativeRender loop)
 *   4. the render thread owns the virtual input pipeline (gamepad ->
 *      UnityEngine.Input icall takeover), the /dev/shm/u4_tap /
 *      u4_key / u4_msg injection files and the per-frame optimization
 *      passes (camera post-effect disable, particle caps) — every knob
 *      comes from game.ini with U4_* env overrides
 *   5. crash handling dumps module-attributed PC/LR, register state and
 *      a /proc/self/maps attribution to stderr + u4-crash.txt
 *
 * Game-specific behavior lives in the plugin (u4_plugin.h).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include "lvltime.h"
#include "partsim.h"
#include "fx_gate.h"
#include "collider_cache.h"
#include "prewarm_guard.h"

#include <SDL2/SDL.h>

#include "android_shim.h"
#include "fmod_sdl_audio.h"
#include "gamepad_evdev.h"
#include "touchscreen_evdev.h"
#include "egl_shim.h"
#include "u4_display_policy.h" /* U4_HAVE_DMABUF for the self-test hook */
#include "error.h"
#include "jni_base.h"
#include "so_util.h"
#include "util.h"
#include "u4_plugin.h"
#include "u4_icall.h"
#include "cpuinfo_shim.h"
#include "u4_paths.h"
#include "../config/u4_config.h"

/* heap arenas: file bytes + segments + slack; Unity .bss is generous */
#define HEAP_MB_MONO  48
#define HEAP_MB_UNITY 256
#define HEAP_MB_MAIN  32

static char g_exit = 0;

/* ---- crash diagnostics: attribute PC to a loaded module ---- */
static struct { const char *name; void *base; size_t size; } g_mods[8];
static int g_mods_n = 0;
void *u4_mod_base(const char *name) {
  for (int i = 0; i < g_mods_n; i++)
    if (strstr(g_mods[i].name, name))
      return g_mods[i].base;
  return NULL;
}
const char *u4_mod_path(const char *name) {
  for (int i = 0; i < g_mods_n; i++)
    if (strstr(g_mods[i].name, name))
      return g_mods[i].name;
  return NULL;
}
static void mod_record(const char *name, void *base, size_t size) {
  if (g_mods_n < 8) { g_mods[g_mods_n].name = name; g_mods[g_mods_n].base = base; g_mods[g_mods_n].size = size; g_mods_n++; }
}
static const char *mod_attr(uintptr_t addr, char *buf, size_t bufsz) {
  for (int i = 0; i < g_mods_n; i++) {
    uintptr_t b = (uintptr_t)g_mods[i].base;
    if (addr >= b && addr < b + g_mods[i].size) {
      snprintf(buf, bufsz, "%s+0x%lx", g_mods[i].name, (unsigned long)(addr - b));
      return buf;
    }
  }
  snprintf(buf, bufsz, "?+0x%lx", (unsigned long)addr);
  return buf;
}
static uintptr_t u4_unity_base(void) {
  for (int i = 0; i < g_mods_n; i++)
    if (strstr(g_mods[i].name, "unity"))
      return (uintptr_t)g_mods[i].base;
  return 0;
}

/* ---- GOT re-binding ----
 * libmono loads FIRST, before the bionic shim table is in its resolution
 * chain — its pthread_kill/cancel already bound to glibc, which derefs
 * bionic pthread_t as a glibc thread struct and crashes. Walk each
 * module's REL tables and rewrite the slots for the signal/cancel family
 * to our shims. */
#include <elf.h>
extern int u4_pthread_kill(unsigned long, int);
extern int u4_pthread_cancel(unsigned long);
extern int u4_tkill(int, int);
extern int u4_tgkill(int, int, int);
extern int u4_kill(int, int);
extern int u4_kill_other_threads_np(void);
extern int b_setjmp(void);
extern int b_sigsetjmp(void);
extern void b_longjmp(void);
extern int u4_sigaction(int, const void *, void *);
extern int u4_sigemptyset(uint32_t *);
extern int u4_sigfillset(uint32_t *);
extern int u4_sigaddset(uint32_t *, int);
extern int u4_sigdelset(uint32_t *, int);
extern int u4_sigismember(const uint32_t *, int);
extern int u4_sigprocmask(int, const uint32_t *, uint32_t *);
extern int u4_pthread_sigmask(int, const uint32_t *, uint32_t *);
extern int u4_sigsuspend(const uint32_t *);
extern long u4_sysconf(int);
extern long u4_syscall(long, long, long, long, long, long, long);
extern int u4_sem_init(void *, int, unsigned int);
extern int u4_sem_destroy(void *);
extern int u4_sem_post(void *);
extern int u4_sem_wait(void *);
extern int u4_sem_trywait(void *);
extern int u4_sem_getvalue(void *, int *);
extern int u4_raise(int);
extern void u4_abort(void);
extern int u4_pthread_getattr_np(unsigned long, void *);
extern int u4_pthread_attr_getstack(const void *, void **, size_t *);
extern size_t u4_pthread_attr_getstacksize_b(const void *);
extern void *u4_pthread_attr_getstackaddr_b(const void *);
extern void u4_exit(int);
extern int u4_open64(const char *, int);
extern int u4_access(const char *, int);
extern int u4_kill(int, int);

/* ---- virtual input ----
 * Take over the six UnityEngine.Input icalls and feed touches + mouse
 * straight from our state machine, bypassing the engine input dispatch
 * (which cannot complete under the fake environment). */
int u4_vi_state = 0; /* 0 IDLE, 1 BEGAN, 2 HOLD, 3 ENDED */
float u4_vi_x = 320, u4_vi_y = 240, u4_vi_dx = 0, u4_vi_dy = 0;
/* the pad snapshot frozen for the current Unity frame. The render loop
 * advances it once per frame before render, so every input icall in that
 * frame reads identical edges (GetMouseButton(0) == KeyCode 323, the
 * independent B == Mouse1/324, unmapped mouse buttons 0). */
static U4PadFrame g_frame;
static const char *const u4_pad_names[U4_ACTIONS] = {
    "click", "cancel", "skill1", "skill2", "skill3", "next"};
static int (*u4_real_screen_w)(void);
static int (*u4_real_screen_h)(void);
int u4_screen_w = 128, u4_screen_h = 128; /* the engine reports a small
 * boot screen until it applies a resolution; lazily re-synced from the
 * real icall on the first touchCount poll */

/* map SDL top-left fb coords -> game input coords. The engine may report
 * a virtual Screen size different from the real panel while rendering a
 * larger viewport; UI toolkits gate touches on Screen space, so feed
 * Screen space. */
static void u4_vi_map(float sx, float sy, float *gx, float *gy) {
  int lw = u4_screen_w ? u4_screen_w : u4_logic_w;
  int lh = u4_screen_h ? u4_screen_h : u4_logic_h;
  *gx = sx * lw / sonic_screen_w;
  /* NO y flip — WorldToScreenPoint proved touch y matches SDL's top-left
   * origin on Unity 4.7 builds that use bottom-left GetTouch coords only
   * through this mapping. */
  *gy = sy * lh / sonic_screen_h;
}

/* Touch is 40 bytes with m_FingerId at +0 (Unity 4.7 dnfile-verified:
 * 7 fields, 7 getters). */
typedef struct {
  int32_t fingerId;   /* +0x00 */
  float pos[2];       /* +0x04 left-bottom origin */
  float rawPos[2];    /* +0x0c */
  float deltaPos[2];  /* +0x14 */
  float deltaTime;    /* +0x1c */
  int32_t tapCount;   /* +0x20 */
  int32_t phase;      /* +0x24 0 Began 1 Moved 2 Stationary 3 Ended */
} Unity47Touch;
static int (*u4_real_touchcount)(void);
static void (*u4_real_gettouch)(void *, int);      /* (out, index) */
static void (*u4_real_mousepos)(void *);           /* out Vector3 */
static unsigned char (*u4_real_getkeyint)(int);
static unsigned char (*u4_real_getkeydownint)(int);
static unsigned char (*u4_real_getkeyupint)(int);
static int u4_held(int phase) { return phase == U4_BEGAN || phase == U4_HELD; }
/* injected camera keys/axis (see u4_dpad_camera_poll below): the game's
 * own camera controller reads them as held through the key/axis paths */
static int u4_cam_key_l, u4_cam_key_r;
static float u4_cam_scroll;
/* one left-button source — button 0 (Mouse0/KeyCode 323) reads the touch
 * channel's state machine, so a pad click and a /dev/shm/u4_tap injection
 * report identically on the touch, mouse and KeyCode paths; the other
 * buttons stay the pad's independent channels. */
static int u4_vi_btn(int b) {
  return b == 0 ? u4_vi_state : u4_pad_mouse(&g_frame, b);
}
static unsigned char u4_vi_getkeyint(int kc) {
  if (kc >= 323 && kc <= 329) return u4_held(u4_vi_btn(kc - 323));
  if (u4_held(u4_pad_key(&g_frame, kc))) return 1;
  /* injected camera rotation keys — the game's own camera controller
   * (Unity KeyCode convention, e.g. Q=113/E=101) reads them as held */
  if ((u4_cam_key_l && kc == u4_cam_key_l) || (u4_cam_key_r && kc == u4_cam_key_r))
    return 1;
  return u4_real_getkeyint ? u4_real_getkeyint(kc) : 0;
}
static unsigned char u4_vi_getkeydownint(int kc) {
  if (kc >= 323 && kc <= 329) return u4_vi_btn(kc - 323) == U4_BEGAN;
  if (u4_pad_key(&g_frame, kc) == U4_BEGAN) return 1;
  return u4_real_getkeydownint ? u4_real_getkeydownint(kc) : 0;
}
static unsigned char u4_vi_getkeyupint(int kc) {
  if (kc >= 323 && kc <= 329) return u4_vi_btn(kc - 323) == U4_ENDED;
  if (u4_pad_key(&g_frame, kc) == U4_ENDED) return 1;
  return u4_real_getkeyupint ? u4_real_getkeyupint(kc) : 0;
}
static int u4_cancel_pending = 0;

/* ---- D-pad camera: key/axis injection + main-thread poll ----
 * The plugin decides per frame whether a 3D camera controller owns the
 * D-pad. While it does, the pad core keeps the hat out of the cursor mix
 * (gamepad_evdev reads u4_dpad_cam_active) and the walk drag is
 * synthesized from the left stick alone. Steering goes either through
 * the plugin writing the controller's own fields, or — when the game's
 * controller reads Input itself — through these injected key/axis slots
 * so its Update() does the work with native damping. */
void u4_input_set_cam_keys(int key_left, int key_right, float scroll_axis) {
  u4_cam_key_l = key_left;
  u4_cam_key_r = key_right;
  u4_cam_scroll = scroll_axis;
}

/* UnityEngine.Input::GetAxis/GetAxisRaw (softfp float return). Override
 * ONLY the "Mouse ScrollWheel" axis while a scroll value is injected;
 * every other axis (and every call while the feature is idle) forwards
 * to the real icall untouched. */
static uint32_t (*u4_real_getaxis)(void *);
static uint32_t (*u4_real_getaxisraw)(void *);
static int u4_vi_axis_override(void *axis_name, uint32_t *out) {
  if (u4_cam_scroll == 0.0f || !axis_name) return 0;
  char nm[40];
  u4_monostr_ascii(axis_name, nm, sizeof nm);
  if (strcmp(nm, "Mouse ScrollWheel") != 0) return 0;
  memcpy(out, &u4_cam_scroll, 4);
  return 1;
}
static uint32_t u4_vi_getaxis(void *axis_name) {
  uint32_t b;
  if (u4_vi_axis_override(axis_name, &b)) return b;
  return u4_real_getaxis ? u4_real_getaxis(axis_name) : 0;
}
static uint32_t u4_vi_getaxisraw(void *axis_name) {
  uint32_t b;
  if (u4_vi_axis_override(axis_name, &b)) return b;
  return u4_real_getaxisraw ? u4_real_getaxisraw(axis_name) : 0;
}

/* Called from the touchCount takeover, frame-guarded so it runs at most
 * once per Unity frame even when touchCount is polled repeatedly.
 * /dev/shm/u4_dpad ("<hx> <hy> <frames>") overrides the physical hat for
 * N frames — the same injection pattern as u4_tap, for automated tests. */
extern volatile unsigned long sonic_frame_for_imports;
static void u4_dpad_camera_poll(void) {
  static unsigned long last_frame = (unsigned long)-1;
  if (!u4_plugin_impl.on_dpad_camera) return;
  if (sonic_frame_for_imports == last_frame) return;
  last_frame = sonic_frame_for_imports;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double now = ts.tv_sec + ts.tv_nsec * 1e-9;
  static double last_t;
  float dt = (float)(now - last_t);
  last_t = now;
  if (dt < 0.001f) dt = 0.001f;
  if (dt > 0.1f) dt = 0.1f;
  static int inj_frames, inj_hx, inj_hy;
  int inj_active = inj_frames > 0;
  if (inj_active) {
    inj_frames--;
  } else {
    FILE *df = fopen("/dev/shm/u4_dpad", "r");
    if (df) {
      int hx = 0, hy = 0, n = 0;
      if (fscanf(df, "%d %d %d", &hx, &hy, &n) == 3 && n > 0) {
        inj_hx = hx < 0 ? -1 : (hx > 0 ? 1 : 0);
        inj_hy = hy < 0 ? -1 : (hy > 0 ? 1 : 0);
        inj_frames = n - 1; /* this frame already counts as the first */
        inj_active = 1;
        fprintf(stderr, "[CAM] u4_dpad inject %d,%d x%d\n", inj_hx, inj_hy, n);
      }
      fclose(df);
      unlink("/dev/shm/u4_dpad");
    }
  }
  int active = u4_plugin_impl.on_dpad_camera(
      inj_active ? inj_hx : g_frame.hat_x, inj_active ? inj_hy : g_frame.hat_y,
      dt);
  u4_dpad_cam_active = active;
  if (!active) u4_input_set_cam_keys(0, 0, 0.0f);
}

static int u4_vi_touchcount(void) {
  /* main-thread safe point: the game plugin may walk/fix the managed
   * object tree here (every UI frame polls touchCount). */
  if (u4_plugin_impl.on_touch_poll)
    u4_plugin_impl.on_touch_poll();
  u4_dpad_camera_poll();
  if (u4_cancel_pending) {
    u4_cancel_pending = 0;
    if (u4_plugin_impl.on_cancel_main)
      u4_plugin_impl.on_cancel_main();
  }
  if (!u4_screen_w && u4_real_screen_w) {
    u4_screen_w = u4_real_screen_w();
    u4_screen_h = u4_real_screen_h();
    fprintf(stderr, "[VI] Screen synced %dx%d\n", u4_screen_w, u4_screen_h);
  }
  int r = u4_vi_state != 0 ? 1 : 0;
  static int n = 0;
  if (n++ < 12) fprintf(stderr, "[VI] touchCount -> %d\n", r);
  return r;
}
static void u4_vi_gettouch(void *out, int index) {
  static int n = 0;
  if (n++ < 12) /* verify arg order: (out,index) => a0=ptr a1=small int */
    fprintf(stderr, "[VI] GetTouch(a0=%p a1=0x%x)\n", out, index);
  if (!out) return;
  Unity47Touch t = {0};
  t.fingerId = 0;
  u4_vi_map(u4_vi_x, u4_vi_y, &t.pos[0], &t.pos[1]);
  t.rawPos[0] = t.pos[0]; t.rawPos[1] = t.pos[1];
  t.deltaPos[0] = u4_vi_dx; t.deltaPos[1] = u4_vi_dy;
  t.deltaTime = 0.016f;
  t.tapCount = 1;
  t.phase = u4_vi_state == 1 ? 0 : 3; /* Began or Ended */
  if (u4_vi_state == 2) t.phase = (u4_vi_dx || u4_vi_dy) ? 1 : 2; /* Moved / Stationary */
  *(Unity47Touch *)out = t;
  if (n < 400)
    fprintf(stderr,
            "[VI] GetTouch -> (%.0f,%.0f) phase=%d [screen %dx%d]\n", t.pos[0],
            t.pos[1], t.phase, u4_screen_w, u4_screen_h);
}
static void u4_vi_mousepos(void *out) {
  if (!out) return;
  float *v = (float *)out;
  u4_vi_map(u4_vi_x, u4_vi_y, &v[0], &v[1]);
  v[2] = 0.0f;
}
/* Mouse0 == the touch channel (pad A click or file tap), Mouse1 == the
 * independent B button (cancels without ever reading as a second left
 * click). */
static unsigned char u4_vi_mbtn(int b) { return u4_held(u4_vi_btn(b)); }
static unsigned char u4_vi_mbtndown(int b) { return u4_vi_btn(b) == U4_BEGAN; }
static unsigned char u4_vi_mbtnup(int b) { return u4_vi_btn(b) == U4_ENDED; }
static void (*u4_real_add_icall)(const char *, void *);
static void u4_panel_resolution(int width, int height, int fullscreen, int refresh);

/* ---- splash Screen override ----
 * Measured sequence:
 *   [game reads Screen -> picks canvas] -> SetResolution -> [reads Screen
 *   again to lay out the splash] -> draw. The engine's native size only
 *   becomes real much later, so the layout read sees the stale boot size
 *   and draws the splash box scaled into a corner.
 * Override window is BETWEEN the game's SetResolution call and the moment
 * the real icall reports a true size:
 *   - before SetResolution: return the raw boot size so the canvas pick
 *     stays as the game expects;
 *   - after it, while the real size is still the boot default: return
 *     the panel size so the splash lays out fullscreen; when the engine
 *     catches up it reports exactly the panel size, so there is no
 *     discontinuity for menu input mapping. */
static int u4_splash_fix_on(void) {
  return u4_config_bool("video", "splash_fix", 1);
}
static int u4_splash_seen_setres = 0;
static double u4_ts(void) { /* mono clock since first call, for splash timing */
  struct timespec ts;
  static double t0;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double t = ts.tv_sec + ts.tv_nsec * 1e-9;
  if (!t0) t0 = t;
  return t - t0;
}
static int u4_vi_screen_w(void) {
  int r = u4_real_screen_w ? u4_real_screen_w() : 0;
  if (u4_splash_fix_on() && u4_splash_seen_setres &&
      r < 256 && sonic_screen_w > 0) {
    static int n = 0;
    if (n++ < 8) fprintf(stderr, "[splash %.2f] Screen.width %d -> %d\n",
                         u4_ts(), r, sonic_screen_w);
    r = sonic_screen_w;
  }
  u4_screen_w = r;
  static int n = 0, last = -1;
  if (n++ < 4 || r != last)
    fprintf(stderr, "[VI %.2f] Screen.width -> %d\n", u4_ts(), r);
  last = r;
  return r;
}
static int u4_vi_screen_h(void) {
  int r = u4_real_screen_h ? u4_real_screen_h() : 0;
  if (u4_splash_fix_on() && u4_splash_seen_setres &&
      r <= 512 && sonic_screen_h > 0) {
    static int n = 0;
    if (n++ < 8) fprintf(stderr, "[splash %.2f] Screen.height %d -> %d\n",
                         u4_ts(), r, sonic_screen_h);
    r = sonic_screen_h;
  }
  u4_screen_h = r;
  static int n = 0, last = -1;
  if (n++ < 4 || r != last)
    fprintf(stderr, "[VI %.2f] Screen.height -> %d\n", u4_ts(), r);
  last = r;
  return r;
}
/* WWW.isDone forced true: a game whose Start flow waits on a WWW request
 * that can never complete in the fake-net environment hangs behind it.
 * Forcing isDone lets the coroutine finish on its error path. Opt-in via
 * [mono] www_force_done=1. */
static unsigned char (*u4_real_wwwisdone)(void *);
static unsigned char u4_vi_wwwisdone(void *self) {
  unsigned char r = u4_real_wwwisdone ? u4_real_wwwisdone(self) : 0;
  static int n = 0;
  if (n++ < 20) fprintf(stderr, "[VI] WWW.isDone %d -> 1\n", r);
  (void)self;
  return 1;
}
/* GameObject::SendMessage interception — always installed; the plugin
 * sees every (go, method) pair and may swallow the message. */
static void u4_vi_gosend(void *self, void *method, void *value, int options) {
  char m[96] = "?", goname[96] = "?";
  u4_monostr_ascii(method, m, sizeof m);
  if (self && u4_real_objname) {
    void *ns = u4_real_objname(self);
    u4_monostr_ascii(ns, goname, sizeof goname);
  }
  if (u4_vi_state != 0)
    fprintf(stderr, "[VI] SendMessage go=%p(\"%s\") method=\"%s\"\n", self,
            goname, m);
  if (u4_plugin_impl.on_send_message &&
      u4_plugin_impl.on_send_message(self, goname, m)) {
    (void)value; (void)options;
    return; /* plugin consumed the message */
  }
  if (u4_real_gosend) u4_real_gosend(self, method, value, options);
}

/* ---- definitions for the u4_icall.h export surface ---- */
int (*u4_loaded_level)(void);
void *(*u4_main_camera)(void);
int (*u4_effect_enabled)(void *);
void (*u4_enable_effect)(void *, int);
void (*u4_target_rate)(int);
int (*u4_allcams_count)(void);
void (*u4_allcams_fill)(void *);
void *(*u4_tr_getroot)(void *);
int (*u4_ps_count)(void *);
uint32_t (*u4_ps_getrate)(void *);
void (*u4_ps_setrate)(void *, uint32_t);
int (*u4_ps_getmaxp)(void *);
void (*u4_ps_setmaxp)(void *, int);
void (*u4_ps_setemit)(void *, unsigned char);
void (*u4_real_partclear)(void *);
void *(*u4_findobjsof)(void *);
void *(*u4_real_gofind)(void *);
void *(*u4_real_intgo)(void *);
void *(*u4_real_getcomp)(void *, void *);
void *(*u4_real_objname)(void *);
unsigned char (*u4_real_activeinh)(void *);
void (*u4_real_setactive)(void *, int);
void *(*u4_real_gogettr)(void *);
int (*u4_real_childcount)(void *);
void *(*u4_real_getchild)(void *, int);
void (*u4_real_getpos)(void *, float *);
void (*u4_real_getlossy)(void *, float *);
void (*u4_get_local_scale)(void *, float *);
void (*u4_set_local_scale)(void *, float *);
void *(*u4_get_parent)(void *);
unsigned char (*u4_real_colenabled)(void *);
void (*u4_real_colsetenabled)(void *, unsigned char);
unsigned char (*u4_real_colistrigger)(void *);
void (*u4_real_colsettrigger)(void *, unsigned char);
void (*u4_real_boxgetsize)(void *, void *);
void (*u4_real_boxsetsize)(void *, void *);
void *(*u4_real_addcomp)(void *, void *);
void (*u4_real_destroy)(void *, uint32_t);
void (*u4_real_gosend)(void *, void *, void *, int);
void *(*u4_mono_domget)(void);
void *(*u4_mono_strnew)(void *, const char *);
void *(*u4_mono_refltype)(const char *, void *);

/* ---- effect / particle / camera optimization passes ---- */
static void (*u4_set_resolution)(int, int, int, int);
static void (*u4_qs_setblend)(int);                /* QualitySettings::set_blendWeights */
static void (*u4_qs_setshdist)(uint32_t);          /* QualitySettings::set_shadowDistance (softfp) */
static void (*u4_qs_setpix)(int);                  /* QualitySettings::set_pixelLightCount */
static void (*u4_cam_setfarcp)(void *, uint32_t);   /* Camera::set_farClipPlane (softfp) */
static void (*u4_time_setfdt)(uint32_t);            /* Time::set_fixedDeltaTime (softfp) */
static uint32_t (*u4_time_getfdt)(void);            /* Time::get_fixedDeltaTime (softfp) */
static uint32_t (*u4_cam_getfarcp)(void *);         /* Camera::get_farClipPlane (softfp) */
static void (*u4_qs_setlod)(uint32_t);             /* QualitySettings::set_lodBias (softfp) */
static void (*u4_cam_setocc)(void *, int);         /* Camera::set_useOcclusionCulling */
static int (*u4_cam_getocc)(void *);               /* Camera::get_useOcclusionCulling */
static void (*u4_audio_setrate)(int);              /* AudioSettings::set_outputSampleRate */
static int (*u4_audio_getrate)(void);              /* AudioSettings::get_outputSampleRate */
static volatile sig_atomic_t last_level = -1;

/* Disable every component named in [fx] disable_components on one
 * GameObject. Called for every active camera. */
static void u4_fx_disable_camera(void *go, void *dom, const char *tag) {
  static const char *effects[16];
  static int effects_n = -1;
  if (effects_n < 0) {
    effects_n = u4_config_list("fx", "disable_components", effects, 16);
    for (int i = 0; i < effects_n; i++)
      fprintf(stderr, "[display] fx disable: %s\n", effects[i]);
  }
  for (int i = 0; i < effects_n; i++) {
    void *effect = u4_real_getcomp(go, u4_mono_strnew(dom, effects[i]));
    if (effect && u4_effect_enabled(effect)) {
      u4_enable_effect(effect, 0);
      fprintf(stderr, "[display] %s disabled %s\n", tag, effects[i]);
    }
  }
  /* [fx] occlusion_culling: -1 leave the game default, 0 force the
   * Umbra CPU culling OFF (it is the #1 UnityMain hotspot on the
   * reference game's battle scene, ~2 ms/frame), 1 force ON. Applied
   * on the same idempotent camera sweep; only changed cameras log. */
  {
    static int mode = -2;
    if (mode == -2)
      mode = (int)u4_config_int("fx", "occlusion_culling", -1);
    if (mode == 0 || mode == 1) {
      void *cam = u4_real_getcomp(go, u4_mono_strnew(dom, "Camera"));
      if (cam && u4_cam_getocc && u4_cam_setocc &&
          u4_cam_getocc(cam) != mode) {
        u4_cam_setocc(cam, mode);
        fprintf(stderr, "[fx] cam \"%s\" useOcclusionCulling -> %d\n", tag,
                mode);
      }
    }
  }
}

uintptr_t u4_sym_in_mod(const char *mod, const char *symbol);

/* Enumerate every active camera via Camera.get_allCamerasCount/
 * get_allCameras. The managed wrapper allocates the Camera[] on the
 * managed heap; the icall's array layout is self-verified by requiring
 * that main appears in the list. Every failure path still calls fn() on
 * Camera.main — a wrong stride guess must never silently kill the pass. */
static int u4_foreach_camera(void (*fn)(void *, void *, const char *), void *dom) {
  void *cam = u4_main_camera ? u4_main_camera() : NULL;
  void *go = cam ? u4_real_intgo(cam) : NULL;
  int main_done = 0;
  if (go) { fn(go, dom, "main"); main_done = 1; }
  if (!u4_allcams_count || !u4_allcams_fill || !cam) return main_done;
  int n = u4_allcams_count();
  if (n <= 0 || n > 16) return main_done;
  /* the icall allocates its own Camera[] on the managed heap */
  void *arr = ((void *(*)(void))u4_allcams_fill)();
  if (!arr) return main_done;
  int cnt = *(int *)((char *)arr + 0x0c); /* mono 2.x vector length */
  if (cnt <= 0 || cnt > 16 || cnt != n) return main_done;
  for (int off_i = 0; off_i < 3; off_i++) {
    static const unsigned elem_off[3] = {0x10, 0x0c, 0x14};
    unsigned off = elem_off[off_i];
    int main_seen = 0;
    for (int i = 0; i < cnt && !main_seen; i++)
      if (*(void **)((char *)arr + off + (size_t)i * sizeof(void *)) == cam)
        main_seen = 1;
    if (!main_seen) continue; /* wrong stride guess, try the next */
    int used = 0;
    for (int i = 0; i < cnt; i++) {
      void *c2 = *(void **)((char *)arr + off + (size_t)i * sizeof(void *));
      if (!c2 || c2 == cam) continue;
      void *g2 = c2 ? u4_real_intgo(c2) : NULL;
      char nm[48] = "cam";
      if (u4_real_objname && g2)
        u4_monostr_ascii(u4_real_objname(g2), nm, sizeof nm);
      if (g2) { fn(g2, dom, nm); used++; }
    }
    return used + main_done;
  }
  return main_done; /* stride unverifiable — main was still processed */
}

static void u4_opening_effects(void) {
  static int checks;
  static int ran_level;
  if (!u4_loaded_level || !u4_main_camera || !u4_effect_enabled ||
      !u4_enable_effect || !u4_real_intgo || !u4_real_getcomp ||
      !u4_mono_strnew || !u4_mono_domget) return;
  last_level = u4_loaded_level();
  if (last_level <= 1) { checks = 0; ran_level = 0; return; } /* menu / load page */
  if (!u4_fx_gate_active(last_level)) return;
  if (u4_config_bool("fx", "keep_effects", 0)) return;
  if (checks >= 6) {
    /* sustain: mid-level spawns/re-enables (battle skill cameras,
     * cutscene cameras) would escape the original 6-check cap. The sweep
     * is idempotent — only enabled components are touched — and runs
     * every other call (~30 frames) at read-icall cost. */
    if (checks & 1) return;
    void *dom2 = u4_mono_domget();
    if (dom2) u4_foreach_camera(u4_fx_disable_camera, dom2);
    return;
  }
  void *dom = u4_mono_domget();
  if (!dom) return;
  if (ran_level != last_level) {
    ran_level = last_level;
    checks = 0;
  }
  if (!checks) {
    if (u4_target_rate)
      u4_target_rate((int)u4_config_int("timing", "target_fps", 60));
    /* [audio] sample_rate: 0 keeps the engine default; a value in
     * 8000..48000 lowers FMOD's mixing rate (half the DSP cost at
     * 22050/24000 on small handheld speakers). Only re-applied when
     * the live rate differs, so an already-matching engine is never
     * reset mid-game. */
    if (u4_audio_setrate && u4_audio_getrate) {
      long rate = u4_config_int("audio", "sample_rate", 0);
      if (rate >= 8000 && rate <= 48000) {
        int cur = u4_audio_getrate();
        if (cur != (int)rate) {
          u4_audio_setrate((int)rate);
          fprintf(stderr, "[audio] outputSampleRate %d -> %ld\n", cur, rate);
        }
      }
    }
    void *cam = u4_main_camera();
    if (u4_real_objname && cam) {
      char name[64];
      u4_monostr_ascii(u4_real_objname(u4_real_intgo(cam)), name, sizeof name);
      fprintf(stderr, "[display] lvl%d main camera %s\n", (int)last_level, name);
    }
  }
  checks++;
  u4_foreach_camera(u4_fx_disable_camera, dom);
  /* Unity-main CPU levers that do NOT touch SetQualityLevel or MSAA (no
   * flashing). Applied idempotently on the same cadence; each is env-
   * gated for single-variable A/B. blendWeights 1/2 bones cuts CPU
   * skinning; shadowDistance 0 kills the shadow-caster collect;
   * pixelLightCount caps the per-object light loop. */
  {
    const char *e;
    if (u4_qs_setblend && (e = getenv("U4_BLENDW")) && *e) {
      int v = atoi(e);
      if (v == 1 || v == 2 || v == 4) u4_qs_setblend(v);
    }
    if (u4_qs_setshdist && (e = getenv("U4_SHADOWD")) && *e) {
      float f = (float)atof(e);
      uint32_t b; memcpy(&b, &f, 4);
      u4_qs_setshdist(b);
    }
    if (u4_qs_setpix && (e = getenv("U4_PIXLIGHT")) && *e) {
      int v = atoi(e);
      if (v >= 0 && v <= 8) u4_qs_setpix(v);
    }
    /* U4_FARCLIP=<meters>: tighten every camera's far plane; cutting it
     * shrinks the UnityMain cull walk and the Gfx submit. */
    if (u4_cam_setfarcp && (e = getenv("U4_FARCLIP")) && *e) {
      float f = (float)atof(e);
      if (f >= 20.0f && f <= 2000.0f) {
        uint32_t b; memcpy(&b, &f, 4);
        void *cam = u4_main_camera ? u4_main_camera() : NULL;
        if (cam) u4_cam_setfarcp(cam, b);
      }
    }
    /* [timing] fixed_dt=<seconds>: lower the FixedUpdate/PhysX cadence
     * (engine default 0.02 = 50Hz). 0 = leave the engine default; the
     * value is re-applied — the game may rewrite it. */
    if (u4_time_setfdt) {
      double d = u4_config_float("timing", "fixed_dt", 0.0);
      if (d >= 0.016 && d <= 0.1) {
        float f = (float)d;
        uint32_t b; memcpy(&b, &f, 4);
        u4_time_setfdt(b);
      }
    }
    /* U4_LODBIAS=<0.3..1>: shrink LOD switching distances. */
    if (u4_qs_setlod && (e = getenv("U4_LODBIAS")) && *e) {
      float f = (float)atof(e);
      if (f >= 0.2f && f <= 1.5f) {
        uint32_t b; memcpy(&b, &f, 4);
        u4_qs_setlod(b);
      }
    }
    /* U4_FIXEDDT_REPORT=1: log the live fixedDeltaTime + farClipPlane
     * every ~2s to see whether the game rewrites them. */
    if (checks == 3 && ((e = getenv("U4_FIXEDDT_REPORT")) && *e)) {
      if (u4_time_getfdt) {
        uint32_t b = u4_time_getfdt();
        float f; memcpy(&f, &b, 4);
        fprintf(stderr, "[dt] fixedDeltaTime=%.4f\n", (double)f);
      }
      void *cam = u4_main_camera ? u4_main_camera() : NULL;
      if (cam && u4_cam_getfarcp) {
        uint32_t b = u4_cam_getfarcp(cam);
        float f; memcpy(&f, &b, 4);
        fprintf(stderr, "[dt] mainCam farClipPlane=%.1f\n", (double)f);
      }
    }
  }
  /* Return unused pages left behind by the loading and texture buffers
   * on the configured trim level ([fx] trim_level, 0 = never). */
  {
    static long trim_level = -2;
    if (trim_level == -2) trim_level = u4_config_int("fx", "trim_level", 0);
    if (trim_level > 0 && last_level == (sig_atomic_t)trim_level && checks == 6)
      malloc_trim(0);
  }
  (void)0;
}

/* --- particle observation / reduction ---
 * The Shuriken vertex build is fed by the ambient systems instantiated
 * at runtime. Scaling emissionRate alone never drains a saturated
 * system — maxParticles is clamped too ([particles] max, 0=off) and the
 * live backlog above the new cap is dropped once via Internal_Clear.
 * The walk starts from EVERY camera root (deduped), not just
 * Camera.main's subtree; ~5s after the clamp the walk re-lists the
 * systems ([ps-verify]) so the device log proves the count fell.
 * [particles] list=1 lists once per level; U4_PARTICLE_SCALE only
 * touches rate; the game does not rewrite these fields on its own. Float
 * args/returns go through the softfp bit convention. */
static float u4_bits_f(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t u4_f_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

/* Per-system action shared by the tree walk and the FindObjectsOfType
 * list (a level's camera may live in a sibling scene subtree, so the
 * camera-root walk can miss systems that clearly render). */
static void u4_ps_apply(void *ps, void *go, float scale, int max_cap,
                        int print, int *seen, int *touched, int *clamped) {
  if (!ps || !u4_ps_count) return;
  int cnt = u4_ps_count(ps);
  int maxp = u4_ps_getmaxp ? u4_ps_getmaxp(ps) : -1;
  float rate = u4_ps_getrate ? u4_bits_f(u4_ps_getrate(ps)) : -1.0f;
  char name[64] = "";
  if (print && u4_real_objname && go) {
    u4_monostr_ascii(u4_real_objname(go), name, sizeof name);
    if (*seen < 64 || cnt > 200)
      fprintf(stderr, "[ps] %s count=%d rate=%.1f max=%d\n", name, cnt,
              rate, maxp);
  }
  (*seen)++;
  int did = 0;
  if (max_cap > 0 && maxp > max_cap && u4_ps_setmaxp) {
    u4_ps_setmaxp(ps, max_cap);
    /* keep the fill time (max/rate) roughly constant, not just the cap */
    if (u4_ps_getrate && u4_ps_setrate && rate > 0.0f)
      u4_ps_setrate(ps, u4_f_bits(rate * (float)max_cap / (float)maxp));
    if (cnt > max_cap && u4_real_partclear) u4_real_partclear(ps);
    if (print)
      fprintf(stderr, "[ps] %s clamped max %d->%d rate %.1f->%.1f "
              "(clear %d live)\n", name, maxp, max_cap, rate,
              rate > 0.0f ? rate * (float)max_cap / (float)maxp : rate,
              cnt);
    (*clamped)++;
    did = 1;
  }
  if (!did && scale < 0.999f && u4_ps_getrate && u4_ps_setrate &&
      rate > 0.0f) {
    u4_ps_setrate(ps, u4_f_bits(rate * scale));
    (*touched)++;
  }
}

static void u4_ps_walk(void *tr, void *dom, int depth, float scale, int max_cap,
                       int print, int *seen, int *touched, int *clamped) {
  if (depth > 24) return;
  void *go = u4_real_intgo(tr);
  if (go) {
    void *ps = u4_real_getcomp(go, u4_mono_strnew(dom, "ParticleSystem"));
    u4_ps_apply(ps, go, scale, max_cap, print, seen, touched, clamped);
  }
  int n = u4_real_childcount(tr);
  for (int i = 0; i < n; i++) {
    void *ch = u4_real_getchild(tr, i);
    if (ch) u4_ps_walk(ch, dom, depth + 1, scale, max_cap, print, seen,
                       touched, clamped);
  }
}

/* Distinct camera roots for the walk. Falls back to Camera.main's root
 * when the allCameras icalls or the array stride self-check are
 * unavailable — same offsets/order as u4_foreach_camera. */
static int u4_collect_roots(void **roots, int cap, void *dom) {
  (void)dom;
  if (cap <= 0 || !u4_main_camera || !u4_real_gogettr || !u4_tr_getroot)
    return 0;
  int n = 0;
  void *cam = u4_main_camera();
  void *tr = cam ? u4_real_gogettr(cam) : NULL;
  void *root = tr ? u4_tr_getroot(tr) : NULL;
  if (root) roots[n++] = root;
  if (!u4_allcams_count || !u4_allcams_fill || !cam) return n;
  int cnt = u4_allcams_count();
  if (cnt <= 0 || cnt > 16) return n;
  void *(*objclass)(void *) = (void *(*)(void *))u4_sym_in_mod("libmono", "mono_object_get_class");
  void *(*arrnew)(void *, void *, unsigned) =
      (void *(*)(void *, void *, unsigned))u4_sym_in_mod("libmono", "mono_array_new");
  if (!objclass || !arrnew) return n;
  void *klass = objclass(cam);
  if (!klass) return n;
  void *arr = arrnew(dom, klass, (unsigned)cnt);
  if (!arr) return n;
  u4_allcams_fill(arr);
  for (int off_i = 0; off_i < 3; off_i++) {
    static const unsigned elem_off[3] = {0x10, 0x0c, 0x14};
    unsigned off = elem_off[off_i];
    int main_seen = 0;
    for (int i = 0; i < cnt && !main_seen; i++)
      if (*(void **)((char *)arr + off + (size_t)i * sizeof(void *)) == cam)
        main_seen = 1;
    if (!main_seen) continue;
    for (int i = 0; i < cnt && n < cap; i++) {
      void *c2 = *(void **)((char *)arr + off + (size_t)i * sizeof(void *));
      void *t2 = c2 ? u4_real_gogettr(c2) : NULL;
      void *r2 = t2 ? u4_tr_getroot(t2) : NULL;
      if (!r2) continue;
      int dup = 0;
      for (int j = 0; j < n && !dup; j++) dup = roots[j] == r2;
      if (!dup) roots[n++] = r2;
    }
    return n;
  }
  return n;
}

/* list every live MonoBehaviour (class name + GameObject name) once per
 * level; U4_MB_OFF=ClassA,ClassB disables every instance of the listed
 * classes (idempotent, re-run each sweep so late spawns are caught).
 * U4_MB_LIST=1 read-only. */
static void u4_mb_list_pass(void) {
  static int ran_level, done_list;
  const char *list_env = getenv("U4_MB_LIST");
  const char *off_env = getenv("U4_MB_OFF");
  if (!list_env && !off_env) return;
  if (!u4_loaded_level || !u4_real_intgo || !u4_mono_domget) return;
  int lvl = u4_loaded_level();
  if (lvl <= 1) { ran_level = 0; done_list = 0; return; }
  if (ran_level != lvl) { ran_level = lvl; done_list = 0; }
  if (done_list && !off_env) return;
  void *list[512];
  int n = u4_find_all_of_type("UnityEngine.MonoBehaviour", list, 512);
  if (n <= 0) return; /* empty sweep: retry next tick */
  if (!done_list) {
    done_list = 1;
    if (list_env)
      fprintf(stderr, "[mb] === lvl %d: %d MonoBehaviours ===\n", lvl, n);
  }
  void *(*objclass)(void *) =
      (void *(*)(void *))u4_sym_in_mod("libmono", "mono_object_get_class");
  const char *(*clsname)(void *) =
      (const char *(*)(void *))u4_sym_in_mod("libmono", "mono_class_get_name");
  int offed = 0;
  for (int i = 0; i < n; i++) {
    void *mb = list[i];
    void *klass = objclass ? objclass(mb) : NULL;
    const char *cn = klass ? clsname(klass) : NULL;
    void *go = u4_real_intgo(mb);
    char nm[48] = "";
    if (go && u4_real_objname) u4_monostr_ascii(u4_real_objname(go), nm, sizeof nm);
    if (list_env && !off_env)
      fprintf(stderr, "[mb] %-34s %s\n", cn ? cn : "?", nm);
    if (off_env && cn && u4_enable_effect) {
      const char *p = off_env;
      while (*p) {
        const char *q = strchr(p, ',');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (strlen(cn) == len && !strncmp(cn, p, len)) {
          if (u4_effect_enabled && u4_effect_enabled(mb)) {
            u4_enable_effect(mb, 0);
            offed++;
            fprintf(stderr, "[mb] OFF %-28s %s\n", cn, nm);
          }
          break;
        }
        if (!q) break;
        p = q + 1;
      }
    }
  }
  (void)offed;
}

static void u4_particle_pass(void) {
  static int ran_level, retries;
  static int done_list, done_scale, done_max, verify_wait;
  const char *list_env = getenv("U4_PARTICLE_LIST");
  const char *scale_env = getenv("U4_PARTICLE_SCALE");
  long max_cfg = u4_config_int("particles", "max", 150);
  if (!list_env && !scale_env && max_cfg <= 0) return; /* max=0 opt-out */
  if (!u4_loaded_level || !u4_main_camera || !u4_real_gogettr ||
      !u4_tr_getroot || !u4_real_getchild || !u4_real_childcount ||
      !u4_real_intgo || !u4_real_getcomp || !u4_mono_strnew ||
      !u4_mono_domget) return;
  last_level = u4_loaded_level();
  if (last_level <= 1) {
    ran_level = 0; retries = 0; done_list = done_scale = done_max = 0;
    verify_wait = 0;
    return;
  }
  if (ran_level != last_level) {
    ran_level = last_level; retries = 0;
    done_list = done_scale = done_max = 0;
    verify_wait = 0;
  }
  float scale = 1.0f;
  if (scale_env) {
    scale = (float)atof(scale_env);
    if (scale <= 0.0f || scale >= 1.0f) scale = 1.0f;
  }
  int max_cap = (int)max_cfg;
  if (max_cap < 0) max_cap = 0;
  int want_list = list_env && !done_list;
  int want_scale = scale < 0.999f && !done_scale;
  int want_max = max_cap > 0 && !done_max;
  /* ~10 pass ticks (~5s at 60fps) after clamping, re-list once to verify
   * the live counts actually fell. */
  int verifying = 0;
  if (done_max && verify_wait > 0 && --verify_wait == 0) verifying = 1;
  if (!want_list && !want_scale && !want_max && !verifying) return;
  void *dom = u4_mono_domget();
  if (!dom) return;
  int seen = 0, touched = 0, clamped = 0;
  const char *tag = verifying ? "[ps-verify]" : "[ps]";
  int nroots = 0;
  static void *pslist[512];
  int nps = u4_find_all_of_type("UnityEngine.ParticleSystem", pslist, 512);
  if (nps > 0) {
    /* primary: every live PS regardless of scene subtree layout (the
     * camera-root tree misses sibling subtrees). */
    if (want_list || verifying)
      fprintf(stderr, "%s === FindObjectsOfType pass (lvl %d, %d ps) ===\n",
              tag, (int)last_level, nps);
    for (int i = 0; i < nps; i++)
      u4_ps_apply(pslist[i], u4_real_intgo(pslist[i]),
                  want_scale ? scale : 1.0f, want_max ? max_cap : 0,
                  want_list || verifying, &seen, &touched, &clamped);
  } else {
    void *roots[20];
    nroots = u4_collect_roots(roots, 20, dom);
    if (!nroots) return;
    if (want_list || verifying)
      fprintf(stderr, "%s === scene tree pass (lvl %d, %d root(s)) ===\n",
              tag, (int)last_level, nroots);
    for (int i = 0; i < nroots; i++)
      u4_ps_walk(roots[i], dom, 0, want_scale ? scale : 1.0f,
                 want_max ? max_cap : 0, want_list || verifying, &seen,
                 &touched, &clamped);
  }
  /* the first ticks after a level switch can run inside the async-load
   * window where the tree is still empty — an empty sweep must NOT
   * consume the one-shot list/clamp. Retry until something is visible or
   * the retry budget dies. */
  static int diag_n;
  if ((want_max || verifying) && diag_n++ < 24)
    fprintf(stderr, "[ps] sweep lvl=%d mode=%s seen=%d clamped=%d "
            "retries=%d setmaxp=%p\n", (int)last_level,
            nps > 0 ? "findall" : "tree", seen, clamped, retries,
            (void *)u4_ps_setmaxp);
  if (!seen && ++retries > 100) { done_list = done_scale = done_max = 1; }
  if (seen) retries = 0;
  if (want_list && seen) {
    done_list = 1;
    fprintf(stderr, "[ps] total systems: %d\n", seen);
  }
  if (want_scale && touched) {
    done_scale = 1;
    fprintf(stderr, "[ps] emissionRate scaled x%.2f on %d/%d systems\n",
            (double)scale, touched, seen);
  }
  if (want_max && seen) {
    done_max = 1;
    verify_wait = 10;
    fprintf(stderr, "[ps] PS_MAX=%d clamped %d/%d systems (verify in ~5s)\n",
            max_cap, clamped, seen);
  }
  if (verifying)
    fprintf(stderr, "[ps-verify] systems=%d (clamped last pass: %d)\n",
            seen, clamped);
}

/* ---- LoadLevel block-flag flip ----
 * Unity 4.7 funnels every sync Application.LoadLevel into the same 4-arg
 * icall with block=1, which deserializes the whole level on UnityMain.
 * When [timing] async_load=1 (default on), flip block to 0 (the
 * LoadLevelAsync path, UnityWorker threads). Only enable after an IL
 * audit of the game's call sites found nothing but iterator bookkeeping
 * after LoadLevel. */
static void *(*u4_real_loadlevelasync)(void *, int, int, int);
static void *u4_vi_loadlevelasync(void *name, int index, int arg3, int block) {
  static int n = 0;
  int flip = u4_config_bool("timing", "async_load", 1);
  (n++ < 8) &&
      fprintf(stderr, "[LVL] LoadLevel(idx=%d) block=%d -> %d\n", index, block,
              flip ? 0 : block);
  /* scene-request timing on UnityMain (name is a MonoString; the helper
   * tolerates NULL/small pointers). Run on both paths so enter/ret
   * bracket even the block-flipped call. Skip everything (incl. the
   * scene-name read) when lvltime is off. */
  char scene[80];
  if (u4_lvltime_enabled()) {
    if (name) u4_monostr_ascii(name, scene, sizeof scene);
    else scene[0] = 0;
    u4_lvltime_loadlevel_enter(scene, index, block);
  }
  void *ret = u4_real_loadlevelasync ? u4_real_loadlevelasync(name, index, arg3, flip ? 0 : block)
                                     : NULL;
  if (u4_lvltime_enabled()) u4_lvltime_loadlevel_ret(scene, index);
  return ret;
}

/* ---- particle icall trace (partsim) ---- */
static void (*u4_real_partsim)(void *, uint32_t, int);
static void u4_vi_partsim(void *self, uint32_t t_bits, int with_children) {
  u4_partsim_begin();
  if (u4_real_partsim) u4_real_partsim(self, t_bits, with_children);
  u4_partsim_end(t_bits, u4_loaded_level ? u4_loaded_level() : -2);
}
static void (*u4_real_partplay)(void *);
static void u4_vi_partplay(void *self) {
  u4_partsim_play_begin();
  if (u4_real_partplay) u4_real_partplay(self);
  u4_partsim_play_end(u4_loaded_level ? u4_loaded_level() : -2);
}
static void u4_vi_partclear(void *self) {
  if (u4_real_partclear) u4_real_partclear(self);
  u4_partsim_clear(u4_loaded_level ? u4_loaded_level() : -2);
}

/* ---- icall registration dispatcher ---- */
static void u4_add_icall(const char *name, void *fn) {
  if (name && fn) {
    if (!strcmp(name, "UnityEngine.Application::get_loadedLevel")) {
      u4_loaded_level = (void *)fn;
    } else if (strcmp(name, "UnityEngine.Application::LoadLevelAsync") == 0 &&
               !u4_real_loadlevelasync) {
      fprintf(stderr, "[ICALL] takeover %s\n", name);
      u4_real_loadlevelasync = (void *(*)(void *, int, int, int))fn;
      if (u4_config_bool("timing", "async_load", 1))
        fn = (void *)u4_vi_loadlevelasync;
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::Internal_Simulate") &&
               !u4_real_partsim) {
      u4_real_partsim = (void (*)(void *, uint32_t, int))fn;
      if (u4_partsim_enabled()) {
        fprintf(stderr, "[ICALL] probe %s fn=%p\n", name, fn);
        fn = (void *)u4_vi_partsim;
      }
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::Internal_Play") &&
               !u4_real_partplay) {
      u4_real_partplay = (void (*)(void *))fn;
      if (u4_partsim_enabled()) {
        fprintf(stderr, "[ICALL] probe %s fn=%p\n", name, fn);
        fn = (void *)u4_vi_partplay;
      }
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::Internal_Clear") &&
               !u4_real_partclear) {
      u4_real_partclear = (void (*)(void *))fn;
      if (u4_partsim_enabled()) {
        fprintf(stderr, "[ICALL] probe %s fn=%p\n", name, fn);
        fn = (void *)u4_vi_partclear;
      }
    } else if (!strcmp(name, "UnityEngine.Application::set_targetFrameRate")) {
      u4_target_rate = (void *)fn;
    } else if (!strcmp(name, "UnityEngine.Camera::get_allCamerasCount")) {
      u4_allcams_count = (int (*)(void))fn;
    } else if (!strcmp(name, "UnityEngine.Camera::get_allCameras")) {
      u4_allcams_fill = (void (*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.Transform::get_root")) {
      u4_tr_getroot = (void *(*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.QualitySettings::set_blendWeights") &&
               !u4_qs_setblend) {
      u4_qs_setblend = (void (*)(int))fn;
    } else if (!strcmp(name, "UnityEngine.QualitySettings::set_shadowDistance") &&
               !u4_qs_setshdist) {
      u4_qs_setshdist = (void (*)(uint32_t))fn;
    } else if (!strcmp(name, "UnityEngine.QualitySettings::set_pixelLightCount") &&
               !u4_qs_setpix) {
      u4_qs_setpix = (void (*)(int))fn;
    } else if (!strcmp(name, "UnityEngine.Camera::set_farClipPlane") &&
               !u4_cam_setfarcp) {
      u4_cam_setfarcp = (void (*)(void *, uint32_t))fn;
    } else if (!strcmp(name, "UnityEngine.Time::set_fixedDeltaTime") &&
               !u4_time_setfdt) {
      u4_time_setfdt = (void (*)(uint32_t))fn;
    } else if (!strcmp(name, "UnityEngine.Time::get_fixedDeltaTime") &&
               !u4_time_getfdt) {
      u4_time_getfdt = (uint32_t (*)(void))fn;
    } else if (!strcmp(name, "UnityEngine.Camera::get_farClipPlane") &&
               !u4_cam_getfarcp) {
      u4_cam_getfarcp = (uint32_t (*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.QualitySettings::set_lodBias") &&
               !u4_qs_setlod) {
      u4_qs_setlod = (void (*)(uint32_t))fn;
    } else if (!strcmp(name, "UnityEngine.Camera::set_useOcclusionCulling") &&
               !u4_cam_setocc) {
      u4_cam_setocc = (void (*)(void *, int))fn;
    } else if (!strcmp(name, "UnityEngine.Camera::get_useOcclusionCulling") &&
               !u4_cam_getocc) {
      u4_cam_getocc = (int (*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.AudioSettings::set_outputSampleRate") &&
               !u4_audio_setrate) {
      u4_audio_setrate = (void (*)(int))fn;
    } else if (!strcmp(name, "UnityEngine.AudioSettings::get_outputSampleRate") &&
               !u4_audio_getrate) {
      u4_audio_getrate = (int (*)(void))fn;
    } else if (!strcmp(name, "UnityEngine.Object::FindObjectsOfType") &&
               !u4_findobjsof) {
      u4_findobjsof = (void *(*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::get_particleCount")) {
      u4_ps_count = (int (*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::get_emissionRate")) {
      u4_ps_getrate = (uint32_t (*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::set_emissionRate")) {
      u4_ps_setrate = (void (*)(void *, uint32_t))fn;
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::get_maxParticles")) {
      u4_ps_getmaxp = (int (*)(void *))fn;
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::set_maxParticles")) {
      u4_ps_setmaxp = (void (*)(void *, int))fn;
    } else if (!strcmp(name, "UnityEngine.ParticleSystem::set_enableEmission")) {
      u4_ps_setemit = (void (*)(void *, unsigned char))fn;
    } else if (!strcmp(name, "UnityEngine.Camera::get_main")) {
      u4_main_camera = (void *)fn;
    } else if (!strcmp(name, "UnityEngine.Behaviour::get_enabled")) {
      u4_effect_enabled = (void *)fn;
    } else if (!strcmp(name, "UnityEngine.Behaviour::set_enabled")) {
      u4_enable_effect = (void *)fn;
    } else if (strstr(name, "Input::get_touchCount") && !u4_real_touchcount) {
      u4_real_touchcount = (int (*)(void))fn;
      fprintf(stderr, "[ICALL] takeover %s\n", name);
      fn = (void *)u4_vi_touchcount;
    } else if (strcmp(name, "UnityEngine.Input::GetTouch") == 0 ||
               strcmp(name, "UnityEngine.iPhoneInput::GetTouch") == 0) {
      fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
      fn = (void *)u4_vi_gettouch;
    } else if (strcmp(name, "UnityEngine.iPhoneInput::get_touchCount") == 0) {
      fprintf(stderr, "[ICALL] takeover %s\n", name);
      fn = (void *)u4_vi_touchcount;
    } else if (strstr(name, "Input::INTERNAL_get_mousePosition") ||
               strstr(name, "Input::get_mousePosition")) {
      fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
      fn = (void *)u4_vi_mousepos;
    } else if (strcmp(name, "UnityEngine.Screen::SetResolution") == 0) {
      u4_set_resolution = (void (*)(int, int, int, int))fn;
      fn = (void *)u4_panel_resolution;
    } else if (strcmp(name, "UnityEngine.Screen::get_width") == 0) {
      u4_real_screen_w = (int (*)(void))fn;
      fn = (void *)u4_vi_screen_w;
    } else if (strcmp(name, "UnityEngine.Screen::get_height") == 0) {
      u4_real_screen_h = (int (*)(void))fn;
      fn = (void *)u4_vi_screen_h;
    } else if (strcmp(name, "UnityEngine.WWW::get_isDone") == 0) {
      if (u4_config_bool("mono", "www_force_done", 0)) {
        fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
        u4_real_wwwisdone = (unsigned char (*)(void *))fn;
        fn = (void *)u4_vi_wwwisdone;
      }
    } else if (strcmp(name, "UnityEngine.Component::InternalGetGameObject") == 0) {
      if (!u4_real_intgo)
        u4_real_intgo = (void *(*)(void *))fn;
    } else if (strcmp(name, "UnityEngine.Object::Destroy") == 0) {
      if (!u4_real_destroy)
        u4_real_destroy = (void (*)(void *, uint32_t))fn;
    } else if (strcmp(name, "UnityEngine.GameObject::Find") == 0) {
      u4_real_gofind = (void *(*)(void *))fn;
    } else if (strcmp(name, "UnityEngine.GameObject::GetComponentByName") == 0) {
      if (!u4_real_getcomp)
        u4_real_getcomp = (void *(*)(void *, void *))fn;
    } else if (strcmp(name, "UnityEngine.Collider::set_isTrigger") == 0) {
      if (!u4_real_colsettrigger)
        u4_real_colsettrigger = (void (*)(void *, unsigned char))fn;
    } else if (strcmp(name, "UnityEngine.Collider::get_isTrigger") == 0) {
      if (!u4_real_colistrigger)
        u4_real_colistrigger = (unsigned char (*)(void))fn;
    } else if (strcmp(name, "UnityEngine.Collider::get_enabled") == 0) {
      if (!u4_real_colenabled)
        u4_real_colenabled = (unsigned char (*)(void))fn;
    } else if (strcmp(name, "UnityEngine.Collider::set_enabled") == 0) {
      if (!u4_real_colsetenabled)
        u4_real_colsetenabled = (void (*)(void *, unsigned char))fn;
    } else if (strcmp(name, "UnityEngine.BoxCollider::INTERNAL_get_size") == 0) {
      if (!u4_real_boxgetsize)
        u4_real_boxgetsize = (void (*)(void *, void *))fn;
    } else if (!strcmp(name, "UnityEngine.GameObject::get_activeInHierarchy") &&
               !u4_real_activeinh) {
      u4_real_activeinh = (unsigned char (*)(void))fn;
    } else if (strcmp(name, "UnityEngine.Transform::INTERNAL_get_localScale") == 0) {
      u4_get_local_scale = (void (*)(void *, float *))fn;
    } else if (strcmp(name, "UnityEngine.Transform::INTERNAL_set_localScale") == 0) {
      u4_set_local_scale = (void (*)(void *, float *))fn;
    } else if (strcmp(name, "UnityEngine.Transform::get_parentInternal") == 0) {
      u4_get_parent = (void *(*)(void *))fn;
    } else if (strcmp(name, "UnityEngine.Transform::INTERNAL_get_lossyScale") == 0) {
      if (!u4_real_getlossy)
        u4_real_getlossy = (void (*)(void *, float *))fn;
    } else if (strcmp(name, "UnityEngine.BoxCollider::INTERNAL_set_size") == 0) {
      if (!u4_real_boxsetsize)
        u4_real_boxsetsize = (void (*)(void *, void *))fn;
    } else if (strstr(name, "AddComponent")) {
      if (strcmp(name, "UnityEngine.GameObject::AddComponent") == 0 &&
          !u4_real_addcomp) /* STRING version — NOT WithType (that one eats
                              * a MonoReflectionType*, we pass MonoString*) */
        u4_real_addcomp = (void *(*)(void *, void *))fn;
    } else if (strcmp(name, "UnityEngine.Transform::INTERNAL_get_position") == 0) {
      if (!u4_real_getpos)
        u4_real_getpos = (void (*)(void *, float *))fn;
    } else if (strcmp(name, "UnityEngine.GameObject::get_transform") == 0) {
      if (!u4_real_gogettr)
        u4_real_gogettr = (void *(*)(void))fn;
    } else if (strcmp(name, "UnityEngine.Transform::get_childCount") == 0) {
      if (!u4_real_childcount)
        u4_real_childcount = (int (*)(void))fn;
    } else if (strcmp(name, "UnityEngine.Transform::GetChild") == 0) {
      if (!u4_real_getchild)
        u4_real_getchild = (void *(*)(void *, int))fn;
    } else if (strcmp(name, "UnityEngine.GameObject::SetActive") == 0) {
      if (!u4_real_setactive)
        u4_real_setactive = (void (*)(void *, int))fn; /* capture only */
    } else if (strcmp(name, "UnityEngine.GameObject::SendMessage") == 0) {
      /* always intercept — the plugin sees every (go, method) pair and
       * may consume the message */
      u4_real_gosend = (void (*)(void *, void *, void *, int))fn;
      fn = (void *)u4_vi_gosend;
    } else if (strcmp(name, "UnityEngine.Object::get_name") == 0) {
      if (!u4_real_objname)
        u4_real_objname = (void *(*)(void))fn; /* read-only capture, no wrap */
    } else if (strcmp(name, "UnityEngine.Input::GetKeyInt") == 0) {
      fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
      u4_real_getkeyint = (unsigned char (*)(int))fn;
      fn = (void *)u4_vi_getkeyint;
    } else if (strcmp(name, "UnityEngine.Input::GetKeyDownInt") == 0) {
      fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
      u4_real_getkeydownint = (unsigned char (*)(int))fn;
      fn = (void *)u4_vi_getkeydownint;
    } else if (strcmp(name, "UnityEngine.Input::GetKeyUpInt") == 0) {
      fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
      u4_real_getkeyupint = (unsigned char (*)(int))fn;
      fn = (void *)u4_vi_getkeyupint;
    } else if (strcmp(name, "UnityEngine.Input::GetMouseButton") == 0) {
      fprintf(stderr, "[ICALL] takeover %s\n", name);
      fn = (void *)u4_vi_mbtn;
    } else if (strcmp(name, "UnityEngine.Input::GetMouseButtonDown") == 0) {
      fprintf(stderr, "[ICALL] takeover %s\n", name);
      fn = (void *)u4_vi_mbtndown;
    } else if (strcmp(name, "UnityEngine.Input::GetMouseButtonUp") == 0) {
      fprintf(stderr, "[ICALL] takeover %s\n", name);
      fn = (void *)u4_vi_mbtnup;
    } else if (!strcmp(name, "UnityEngine.Input::GetAxis") && !u4_real_getaxis &&
               u4_plugin_impl.on_dpad_camera) {
      /* dpad-camera only: the wrapper forwards everything except an
       * injected Mouse ScrollWheel, so idle cost is one float compare */
      fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
      u4_real_getaxis = (uint32_t (*)(void *))fn;
      fn = (void *)u4_vi_getaxis;
    } else if (!strcmp(name, "UnityEngine.Input::GetAxisRaw") &&
               !u4_real_getaxisraw && u4_plugin_impl.on_dpad_camera) {
      fprintf(stderr, "[ICALL] takeover %s fn=%p\n", name, fn);
      u4_real_getaxisraw = (uint32_t (*)(void *))fn;
      fn = (void *)u4_vi_getaxisraw;
    } else if (strstr(name, "Input::")) {
      static int n = 0;
      if (n++ < 40) fprintf(stderr, "[ICALL] reg %s -> %p\n", name, fn);
    }
  }
  if (u4_real_add_icall) u4_real_add_icall(name, fn);
}

/* Screen.SetResolution clamp: the game may request a LARGER virtual
 * canvas than the panel; pass it through when it fits, otherwise pass
 * the panel size (GLES clamps it fullscreen anyway, but the engine's own
 * layout math should see real numbers). */
static void u4_panel_resolution(int width, int height, int fullscreen, int refresh) {
  if (!u4_splash_seen_setres) {
    u4_splash_seen_setres = 1;
    fprintf(stderr, "[splash %.2f] SetResolution %dx%d seen -> layout override on\n",
            u4_ts(), width, height);
  }
  if (width <= sonic_screen_w && height <= sonic_screen_h) {
    u4_set_resolution(width, height, fullscreen, refresh);
    return;
  }
  fprintf(stderr, "[display] Screen.SetResolution %dx%d -> %dx%d\n",
          width, height, sonic_screen_w, sonic_screen_h);
  u4_set_resolution(sonic_screen_w, sonic_screen_h, fullscreen, refresh);
}

/* ---- GOT slot rewriting ---- */
static void u4_patch_got(uintptr_t mbase, const char *mod) {
  /* arena copies may lack usable section headers — read them from the
   * ORIGINAL .so file next to the loader (cwd = game dir), then write
   * the matched slots inside the arena via r_offset. */
  FILE *f = fopen(mod, "rb");
  if (!f) { fprintf(stderr, "[got-patch] %s: cannot open\n", mod); return; }
  Elf32_Ehdr eh;
  if (fread(&eh, sizeof eh, 1, f) != 1 || memcmp(eh.e_ident, ELFMAG, 4) ||
      eh.e_shoff == 0 || eh.e_shnum == 0) {
    fprintf(stderr, "[got-patch] %s: bad file\n", mod);
    fclose(f); return;
  }
  Elf32_Shdr *sh = malloc(eh.e_shnum * sizeof(Elf32_Shdr));
  fseek(f, eh.e_shoff, SEEK_SET);
  if (fread(sh, sizeof(Elf32_Shdr), eh.e_shnum, f) != eh.e_shnum) {
    free(sh); fclose(f); return;
  }
  Elf32_Sym *dynsym = NULL;
  char *dynstr = NULL;
  for (int i = 0; i < eh.e_shnum; i++)
    if (sh[i].sh_type == SHT_DYNSYM && sh[i].sh_link < eh.e_shnum) {
      dynsym = malloc(sh[i].sh_size);
      fseek(f, sh[i].sh_offset, SEEK_SET);
      fread(dynsym, sh[i].sh_size, 1, f);
      dynstr = malloc(sh[sh[i].sh_link].sh_size);
      fseek(f, sh[sh[i].sh_link].sh_offset, SEEK_SET);
      fread(dynstr, sh[sh[i].sh_link].sh_size, 1, f);
      break;
    }
  int patched = 0;
  if (dynsym && dynstr) {
    for (int i = 0; i < eh.e_shnum; i++) {
      if (sh[i].sh_type != SHT_REL || sh[i].sh_size == 0) continue;
      Elf32_Rel *rels = malloc(sh[i].sh_size);
      fseek(f, sh[i].sh_offset, SEEK_SET);
      if (fread(rels, sh[i].sh_size, 1, f) != 1) { free(rels); continue; }
      for (unsigned j = 0; j < sh[i].sh_size / sizeof(Elf32_Rel); j++) {
        unsigned sym = ELF32_R_SYM(rels[j].r_info);
        if (!sym) continue;
        const char *name = dynstr + dynsym[sym].st_name;
        uintptr_t repl = 0;
        if (!strcmp(name, "pthread_kill")) repl = (uintptr_t)u4_pthread_kill;
        else if (!strcmp(name, "pthread_cancel")) repl = (uintptr_t)u4_pthread_cancel;
        else if (!strcmp(name, "tkill")) repl = (uintptr_t)u4_tkill;
        else if (!strcmp(name, "tgkill")) repl = (uintptr_t)u4_tgkill;
        else if (!strcmp(name, "kill")) repl = (uintptr_t)u4_kill;
        else if (!strcmp(name, "pthread_kill_other_threads_np"))
          repl = (uintptr_t)u4_kill_other_threads_np;
        else if (!strcmp(name, "setjmp") || !strcmp(name, "_setjmp") ||
                 !strcmp(name, "__setjmp"))
          repl = (uintptr_t)b_setjmp;
        else if (!strcmp(name, "sigsetjmp") || !strcmp(name, "__sigsetjmp"))
          repl = (uintptr_t)b_sigsetjmp;
        else if (!strcmp(name, "longjmp") || !strcmp(name, "_longjmp") ||
                 !strcmp(name, "siglongjmp"))
          repl = (uintptr_t)b_longjmp;
        else if (!strcmp(name, "sigaction")) repl = (uintptr_t)u4_sigaction;
        else if (!strcmp(name, "sigemptyset")) repl = (uintptr_t)u4_sigemptyset;
        else if (!strcmp(name, "sigfillset")) repl = (uintptr_t)u4_sigfillset;
        else if (!strcmp(name, "sigaddset")) repl = (uintptr_t)u4_sigaddset;
        else if (!strcmp(name, "sigdelset")) repl = (uintptr_t)u4_sigdelset;
        else if (!strcmp(name, "sigismember")) repl = (uintptr_t)u4_sigismember;
        else if (!strcmp(name, "sigprocmask")) repl = (uintptr_t)u4_sigprocmask;
        else if (!strcmp(name, "pthread_sigmask")) repl = (uintptr_t)u4_pthread_sigmask;
        else if (!strcmp(name, "sigsuspend")) repl = (uintptr_t)u4_sigsuspend;
        else if (!strcmp(name, "sysconf")) repl = (uintptr_t)u4_sysconf;
        else if (!strcmp(name, "syscall")) repl = (uintptr_t)u4_syscall;
        else if (!strcmp(name, "sem_init")) repl = (uintptr_t)u4_sem_init;
        else if (!strcmp(name, "sem_destroy")) repl = (uintptr_t)u4_sem_destroy;
        else if (!strcmp(name, "sem_post")) repl = (uintptr_t)u4_sem_post;
        else if (!strcmp(name, "sem_wait")) repl = (uintptr_t)u4_sem_wait;
        else if (!strcmp(name, "sem_trywait")) repl = (uintptr_t)u4_sem_trywait;
        else if (!strcmp(name, "sem_getvalue")) repl = (uintptr_t)u4_sem_getvalue;
        else if (!strcmp(name, "exit")) repl = (uintptr_t)u4_exit;
        else if (!strcmp(name, "open64")) repl = (uintptr_t)u4_open64;
        else if (!strcmp(name, "access")) repl = (uintptr_t)u4_access;
        else if (!strcmp(name, "raise")) repl = (uintptr_t)u4_raise;
        else if (!strcmp(name, "abort")) repl = (uintptr_t)u4_abort;
        else if (!strcmp(name, "pthread_getattr_np")) repl = (uintptr_t)u4_pthread_getattr_np;
        else if (!strcmp(name, "pthread_attr_getstack")) repl = (uintptr_t)u4_pthread_attr_getstack;
        else if (!strcmp(name, "pthread_attr_getstacksize")) repl = (uintptr_t)u4_pthread_attr_getstacksize_b;
        else if (!strcmp(name, "pthread_attr_getstackaddr")) repl = (uintptr_t)u4_pthread_attr_getstackaddr_b;
        else if (!strcmp(name, "mono_add_internal_call")) repl = (uintptr_t)u4_add_icall;
        if (repl) {
          *(uintptr_t *)(mbase + rels[j].r_offset) = repl;
          fprintf(stderr, "[got-patch] %s: %s -> shim\n", mod, name);
          patched++;
        }
      }
      free(rels);
    }
  }
  if (!patched) fprintf(stderr, "[got-patch] %s: 0 matches\n", mod);
  free(dynsym); free(dynstr); free(sh); fclose(f);
}
static void u4_patch_all_gots(void) {
  for (int i = 0; i < g_mods_n; i++)
    u4_patch_got((uintptr_t)g_mods[i].base, g_mods[i].name);
}

/* ---- crash-path helpers (shared with bionic_shims) ---- */
/* mono_pmip translates a JIT address to "Class:Method () + off" */
void *u4_lookup_mono_pmip(void) {
  static void *cached = (void *)1;
  if (cached == (void *)1)
    cached = (void *)so_find_addr_safe("mono_pmip");
  return cached;
}
/* reusable signal-safe maps lookup */
void u4_dump_map_for(uintptr_t addr) {
  int mfd = open("/proc/self/maps", O_RDONLY);
  if (mfd < 0) return;
  char mbuf[4096], line[256];
  int li = 0;
  ssize_t n;
  while ((n = read(mfd, mbuf, sizeof mbuf)) > 0) {
    for (ssize_t i = 0; i < n; i++) {
      if (mbuf[i] == '\n') {
        line[li] = 0;
        uintptr_t st = 0, en = 0;
        int ci = 0;
        for (char *q = line; *q && *q != '-'; q++, ci++)
          st = st * 16 + (*q <= '9' ? *q - '0' : *q - 'a' + 10);
        for (char *q = line + ci + 1; *q && *q != ' '; q++)
          en = en * 16 + (*q <= '9' ? *q - '0' : *q - 'a' + 10);
        if (addr >= st && addr < en) {
          char out[300];
          int on = snprintf(out, sizeof out, "[MAP4 %lx] %s\n",
                            (unsigned long)addr, line);
          (void)on;
          write(2, out, strlen(out));
        }
        li = 0;
      } else if (li < (int)sizeof line - 1) {
        line[li++] = mbuf[i];
      }
    }
  }
  close(mfd);
}
void u4_scan_stack_text(uintptr_t sp) {
  char mm[96];
  for (int w = 0; w < 80; w++) {
    uintptr_t v;
    memcpy(&v, (void *)(sp + w * 4), sizeof v);
    for (int m = 0; m < g_mods_n; m++) {
      uintptr_t b = (uintptr_t)g_mods[m].base;
      if (v > b && v < b + g_mods[m].size) {
        mod_attr(v & ~1u, mm, sizeof mm);
        fprintf(stderr, "[STACK+%d] %s\n", w * 4, mm);
        break;
      }
    }
  }
}

static void safe_w(const char *s) { write(2, s, strlen(s)); }
static void write_hex(int fd, const char *tag, uintptr_t v) {
  char b[2 * sizeof v + 1];
  int i = sizeof b;
  b[--i] = '\n';
  do {
    b[--i] = "0123456789abcdef"[v & 15];
    v >>= 4;
  } while (v);
  write(fd, tag, strlen(tag));
  write(fd, b + i, sizeof b - i);
}
static void safe_hex(const char *tag, uintptr_t v) {
  write_hex(STDERR_FILENO, tag, v);
}

/* ES rotates exec.log even while the game still holds its descriptor.
 * Keep the last fatal event in the game directory before stack
 * inspection. No stdio or allocation. */
void u4_crash_note(int sig, int code, uintptr_t addr, uintptr_t pc, uintptr_t lr) {
  int fd = open("u4-crash.txt", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
  if (fd < 0) return;
  write_hex(fd, "pid=0x", getpid());
  write_hex(fd, "signal=0x", sig);
  write_hex(fd, "code=0x", code);
  write_hex(fd, "level=0x", last_level);
  write_hex(fd, "addr=0x", addr);
  write_hex(fd, "pc=0x", pc);
  write_hex(fd, "lr=0x", lr);
  for (int i = 0; i < g_mods_n; ++i) {
    write(fd, g_mods[i].name, strlen(g_mods[i].name));
    write_hex(fd, " base=0x", (uintptr_t)g_mods[i].base);
  }
  close(fd);
}
static void on_crash(int sig, siginfo_t *si, void *uc_) {
  /* signal-safe: raw write(2) only — a previous fprintf version died on a
   * corrupted stdio lock held by the crashing thread, swallowing evidence. */
  ucontext_t *uc = (ucontext_t *)uc_;
  u4_crash_note(sig, si->si_code, (uintptr_t)si->si_addr,
                uc->uc_mcontext.arm_pc, uc->uc_mcontext.arm_lr);
  safe_w("\n*** CRASH sig="); safe_hex("", sig);
  safe_hex("*** addr=", (uintptr_t)si->si_addr);
  { char mm4[96]; mod_attr(uc->uc_mcontext.arm_pc, mm4, sizeof mm4);
    safe_w("*** PC@ "); safe_w(mm4); safe_w("\n"); }
  /* attribute PC against /proc/self/maps when no game module matches
   * (libc internals etc.) — raw open/read, signal-safe enough. */
  {
    int mfd = open("/proc/self/maps", O_RDONLY);
    if (mfd >= 0) {
      char mbuf[4096];
      uintptr_t pcv = uc->uc_mcontext.arm_pc;
      char line[256];
      int li = 0;
      ssize_t n;
      while ((n = read(mfd, mbuf, sizeof mbuf)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
          if (mbuf[i] == '\n') {
            line[li] = 0;
            uintptr_t st = 0, en = 0;
            int ci = 0;
            for (char *p = line; *p && *p != '-'; p++, ci++)
              st = st * 16 + (*p <= '9' ? *p - '0' : *p - 'a' + 10);
            for (char *p = line + ci + 1; *p && *p != ' '; p++)
              en = en * 16 + (*p <= '9' ? *p - '0' : *p - 'a' + 10);
            if (pcv >= st && pcv < en) {
              safe_w("*** MAP: ");
              write(2, line, li);
              write(2, "\n", 1);
            }
            li = 0;
          } else if (li < (int)sizeof line - 1) {
            line[li++] = mbuf[i];
          }
        }
      }
      close(mfd);
    }
  }
  safe_hex("*** PC=", uc->uc_mcontext.arm_pc);
  if (uc->uc_mcontext.arm_pc > 0x1000)
    safe_hex("*PC=", *(uint32_t *)(uc->uc_mcontext.arm_pc & ~3u));
  else
    safe_w("*PC=(null-pc, unreadable)\n");
  safe_hex("*** LR=", uc->uc_mcontext.arm_lr);
  safe_hex("*** SP=", uc->uc_mcontext.arm_sp);
  safe_hex("*** R0=", uc->uc_mcontext.arm_r0);
  safe_hex("*** R1=", uc->uc_mcontext.arm_r1);
  safe_hex("*** R2=", uc->uc_mcontext.arm_r2);
  safe_hex("*** R3=", uc->uc_mcontext.arm_r3);
  { char mm[96]; mod_attr(uc->uc_mcontext.arm_lr, mm, sizeof mm);
    safe_w("*** LR@ "); safe_w(mm); safe_w("\n"); }
  /* mono_pmip: attribute the JIT frame if mono is up */
  {
    extern void *u4_lookup_mono_pmip(void);
    typedef char *(*pmip_fn)(void *);
    static pmip_fn p_pmip;
    if (!p_pmip) p_pmip = (pmip_fn)u4_lookup_mono_pmip();
    if (p_pmip) {
      char *m = p_pmip((void *)(uintptr_t)uc->uc_mcontext.arm_pc);
      if (m) { safe_w("*** mono: "); safe_w(m); safe_w("\n"); }
    }
  }
  /* stack scan for module return addresses */
  uintptr_t sp = uc->uc_mcontext.arm_sp;
  int shown = 0;
  for (int i = 0; i < 256 && shown < 12; i++) {
    uintptr_t w;
    memcpy(&w, (void *)(sp + i * 4), sizeof w);
    uintptr_t cand = w & ~1u;
    for (int m = 0; m < g_mods_n; m++) {
      uintptr_t b = (uintptr_t)g_mods[m].base;
      if (cand >= b && cand < b + g_mods[m].size && cand - b < 0x1000000) {
        char tag[16];
        int n = snprintf(tag, sizeof tag, "*** #%d ", shown);
        (void)n;
        safe_w(tag);
        char mm[96];
        mod_attr(cand, mm, sizeof mm);
        safe_w(mm); safe_w("\n");
        shown++;
        break;
      }
    }
  }
  _exit(99);
}

/* globals referenced by the framework shims: frame counter + started
 * flag gate engine-specific lazy behaviors in gl_hooks.c. We keep the
 * frame counter ticking from the main loop and started=1 after the
 * lifecycle fires. */
void *g_load_base = 0;
volatile unsigned long sonic_frame_for_imports = 0;
volatile int sonic_game_started = 0;

static void on_sigint(int sig) {
  (void)sig;
  g_exit = 1;
}

static DynLibFunction *merge_tables(DynLibFunction *a, int na,
                                    DynLibFunction *b, int nb) {
  DynLibFunction *m = malloc(sizeof(DynLibFunction) * (na + nb));
  if (!m)
    fatal_error("merge_tables: oom");
  if (na)
    memcpy(m, a, sizeof(DynLibFunction) * na);
  if (nb)
    memcpy(m + na, b, sizeof(DynLibFunction) * nb);
  return m;
}

static void load_stage(const char *path, int heap_mb,
                       DynLibFunction *tbl, int n) {
  size_t hs = (size_t)heap_mb * 1024 * 1024;
  void *heap = mmap(NULL, hs, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (heap == MAP_FAILED)
    fatal_error("mmap %d MB for %s failed", heap_mb, path);
  fprintf(stderr, "== loading %s (heap %p, %d MB) ==\n", path, heap, heap_mb);
  fprintf(stderr, "[stage] so_load %s...\n", path);
  if (so_load(path, heap, hs) < 0)
    fatal_error("so_load(%s) failed", path);
  fprintf(stderr, "[stage] so_relocate %s...\n", path);
  if (so_relocate() < 0)
    fatal_error("so_relocate(%s) failed", path);
  fprintf(stderr, "[stage] so_resolve %s...\n", path);
  if (tbl)
    so_resolve(tbl, n, 1); /* taint=1: log unresolved imports, keep going */
  fprintf(stderr, "[stage] so_finalize %s...\n", path);
  so_finalize();
  fprintf(stderr, "[stage] flush_caches %s...\n", path);
  so_flush_caches();
  fprintf(stderr, "[stage] init_array %s...\n", path);
  mod_record(path, heap, hs);
  so_execute_init_array();
  fprintf(stderr, "== %s: text=%p+%zu data=%p+%zu ==\n", path,
          text_base, text_size, data_base, data_size);
}

/* UnityMain thread duties (UnityPlayer.java: everything queued through
 * executeGLThreadJobs runs on this thread): gfx recreate -> resize ->
 * resume -> focus -> render loop -> pause/done */
static unsigned char (*s_render)(void *, void *);
static void (*s_gfx)(void *, void *, void *);
static void (*s_resize)(void *, void *, int, int, int, int);
static void (*s_resume)(void *, void *);
static void (*s_focus)(void *, void *, int);
static void (*s_pause)(void *, void *);
static void (*s_done)(void *, void *);
static void *s_env, *s_thiz;
/* direct C-level escape hatch — UnitySendMessage(GameObject, Method,
 * value) calls C# handlers directly, bypassing the engine's touch
 * dispatch entirely. */
static void (*s_unity_sendmsg)(const char *, const char *, const char *);
static char *u4_find_unity_sym(DynLibFunction *tbl, int n, const char *name) {
  for (int i = 0; i < n; i++)
    if (strcmp(tbl[i].symbol, name) == 0)
      return (char *)tbl[i].func;
  return NULL;
}
/* mono milestone loggers: make boot progress visible */
static void *(*u4_real_jit_init)(const char *, const char *);
static void *(*u4_real_asm_open)(void *, const char *);
static void *u4_mono_jit_init(const char *f, const char *v) {
  fprintf(stderr, "== [mono] mono_jit_init_version(\"%s\", \"%s\") ==\n", f, v);
  return u4_real_jit_init(f, v);
}
static void *u4_mono_asm_open(void *dom, const char *name) {
  void *r = u4_real_asm_open(dom, name);
  fprintf(stderr, "== [mono] assembly_open(\"%s\") = %p ==\n", name, r);
  return r;
}
static void u4_install_mono_loggers(DynLibFunction *tbl, int n) {
  for (int i = 0; i < n; i++) {
    if (strcmp(tbl[i].symbol, "mono_jit_init_version") == 0 && !u4_real_jit_init) {
      u4_real_jit_init = (void *(*)(const char *, const char *))tbl[i].func;
      tbl[i].func = (uintptr_t)u4_mono_jit_init;
    } else if (strcmp(tbl[i].symbol, "mono_domain_assembly_open") == 0 && !u4_real_asm_open) {
      u4_real_asm_open = (void *(*)(void *, const char *))tbl[i].func;
      tbl[i].func = (uintptr_t)u4_mono_asm_open;
    } else if (strcmp(tbl[i].symbol, "mono_add_internal_call") == 0 &&
               !u4_real_add_icall) {
      /* keep the real one so the GOT shim can forward */
      u4_real_add_icall = (void (*)(const char *, void *))tbl[i].func;
      tbl[i].func = (uintptr_t)u4_add_icall;
    }
  }
}

/* walk-mode globals and helpers. gamepad_evdev reads u4_walk_now to
 * steer its cursor mix; the frame pump asks the plugin for the in-game
 * joystick object before synthesizing its drag. */
int u4_walk_now = 0;
static int u4_walk_enabled(void) {
  return u4_config_bool("input", "walk", 1);
}
static int u4_probe_walk_mode(void) {
  if (u4_plugin_impl.probe_walk_mode)
    return u4_plugin_impl.probe_walk_mode();
  return 0;
}

/* ASCII copy of a MonoString (length@+8, UTF16 chars@+12 on mono 2.x). */
void u4_monostr_ascii(void *monostr, char *out, unsigned cap) {
  out[0] = 0;
  if ((uintptr_t)monostr < 0x10000) return;
  int32_t len = *(int32_t *)((char *)monostr + 8);
  uint16_t *chars = (uint16_t *)((char *)monostr + 12);
  if (len < 0 || len > 128) len = len > 128 ? 128 : (len < 0 ? 0 : len);
  unsigned i;
  for (i = 0; i < (unsigned)len && i + 1 < cap; i++) {
    uint16_t c = chars[i];
    out[i] = (c >= 32 && c < 127) ? (char)c : '?';
  }
  out[i] = 0;
}

/* ---- mono field access (plugin surface via u4_icall.h) ----
 * mono_object_get_class / mono_class_get_field_from_name /
 * mono_field_get_value / mono_field_set_value, resolved lazily from
 * libmono's on-disk dynsym (u4_sym_in_mod — the arena maps only the
 * PT_LOAD segments). The MonoClassField* is cached per (class pointer,
 * name literal) so the per-frame camera writes skip the lookup. */
void *(*u4_mono_obj_class)(void *);
void *(*u4_mono_class_field)(void *, const char *);
void (*u4_mono_field_getv)(void *, void *, void *);
void (*u4_mono_field_setv)(void *, void *, void *);

void *u4_mono_field_of(void *obj, const char *name) {
  if (!obj || !name) return NULL;
  if (!u4_mono_obj_class) {
    u4_mono_obj_class = (void *(*)(void *))u4_sym_in_mod("libmono", "mono_object_get_class");
    u4_mono_class_field = (void *(*)(void *, const char *))u4_sym_in_mod("libmono", "mono_class_get_field_from_name");
    u4_mono_field_getv = (void (*)(void *, void *, void *))u4_sym_in_mod("libmono", "mono_field_get_value");
    u4_mono_field_setv = (void (*)(void *, void *, void *))u4_sym_in_mod("libmono", "mono_field_set_value");
  }
  if (!u4_mono_obj_class || !u4_mono_class_field) return NULL;
  void *klass = u4_mono_obj_class(obj);
  if (!klass) return NULL;
  /* match by string, not by literal pointer: equal names from different
   * literals (or stack-built buffers) must share one cache slot */
  static struct { int used; void *klass; char name[48]; void *field; } cache[24];
  int cacheable = strlen(name) < sizeof cache[0].name;
  if (cacheable)
    for (int i = 0; i < 24; i++)
      if (cache[i].used && cache[i].klass == klass &&
          strcmp(cache[i].name, name) == 0)
        return cache[i].field;
  void *f = u4_mono_class_field(klass, name);
  if (cacheable)
    for (int i = 0; i < 24; i++) {
      if (!cache[i].used) {
        cache[i].used = 1;
        cache[i].klass = klass;
        strcpy(cache[i].name, name);
        cache[i].field = f;
        break;
      }
    }
  return f;
}

float u4_mono_get_float(void *obj, const char *name, float def) {
  void *f = u4_mono_field_of(obj, name);
  float v;
  if (!f || !u4_mono_field_getv) return def;
  u4_mono_field_getv(obj, f, &v);
  return v;
}

int u4_mono_set_float(void *obj, const char *name, float v) {
  void *f = u4_mono_field_of(obj, name);
  if (!f || !u4_mono_field_setv) return 0;
  u4_mono_field_setv(obj, f, &v);
  return 1;
}

int u4_mono_get_bool(void *obj, const char *name, int def) {
  void *f = u4_mono_field_of(obj, name);
  unsigned char v;
  if (!f || !u4_mono_field_getv) return def;
  u4_mono_field_getv(obj, f, &v);
  return v != 0;
}

int u4_mono_set_bool(void *obj, const char *name, int v) {
  void *f = u4_mono_field_of(obj, name);
  unsigned char b = v ? 1 : 0;
  if (!f || !u4_mono_field_setv) return 0;
  u4_mono_field_setv(obj, f, &b);
  return 1;
}

static void *u4_render_thread(void *unused) {
  /* core-pinning was tried and reverted — pinning UnityMain to one core
   * starved the UnityWorker pool and dropped frame rates on big.LITTLE
   * A55 arrays. */
  (void)unused;
  extern void *jni_shim_find_native(const char *);
  if (s_gfx) s_gfx(s_env, s_thiz, (void *)android_shim_get_window()); /* NON-null: null means "surface destroyed" to Unity! */
  if (s_resize) s_resize(s_env, s_thiz, sonic_screen_w, sonic_screen_h, sonic_screen_w, sonic_screen_h);
  if (s_resume) s_resume(s_env, s_thiz);
  if (s_focus) s_focus(s_env, s_thiz, 1);
  fprintf(stderr, "== UnityMain: gfx/resize/resume/focus done ==\n");
  {
    int ever_rendered = 0, pre_false = 0;
    extern void *u4_make_motion_event(void);
    extern float u4_me_x, u4_me_y;
    extern int u4_me_action;
    extern int64_t u4_me_down_time;
    extern int64_t u4_monotonic_ms(void);
    /* Unity 4.7 Java-Activity input — touches reach the engine via
     * nativeInjectEvent(MotionEvent). Tap pump: read "x y" from
     * /dev/shm/u4_tap, then fire DOWN -> 2x MOVE -> UP into the engine. */
    unsigned char (*s_inject)(void *, void *, void *) =
        (unsigned char (*)(void *, void *, void *))jni_shim_find_native("nativeInjectEvent");
    void *me_obj = NULL;
    int tap_hold = 0;
    float tap_x = 0, tap_y = 0;
    extern void *u4_make_key_event(void);
    extern int u4_ke_keycode, u4_ke_action;
    if (s_inject) me_obj = u4_make_motion_event();
    unlink("/dev/shm/u4_tap"); /* clear stale taps from a previous run */
    unlink("/dev/shm/u4_key"); /* stale keys killed the engine at boot */
    unlink("/dev/shm/u4_msg");
    unlink("/dev/shm/u4_dpad"); /* stale dpad-camera injection */
    while (!g_exit) {
      struct timespec deadline;
      clock_gettime(CLOCK_MONOTONIC, &deadline);
      deadline.tv_nsec += 1000000000L / 60;
      if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_nsec -= 1000000000L;
        deadline.tv_sec++;
      }
      if (s_inject && me_obj) {
        /* key injector — echo <keycode> > /dev/shm/u4_key fires a
         * KeyEvent DOWN then UP (next frame) into the engine. */
        static void *ke_obj = NULL;
        static int ke_state = 0; /* 0 idle, 1 need UP */
        if (!ke_obj) ke_obj = u4_make_key_event();
        if (ke_state == 1) {
          u4_ke_action = 1; /* ACTION_UP */
          s_inject(s_env, s_thiz, ke_obj);
          fprintf(stderr, "[key-inject] UP %d\n", u4_ke_keycode);
          ke_state = 0;
        } else {
          FILE *kf = fopen("/dev/shm/u4_key", "r");
          if (kf) {
            int kc = 0;
            if (fscanf(kf, "%d", &kc) == 1 && kc) {
              u4_ke_keycode = kc; u4_ke_action = 0; /* ACTION_DOWN */
              s_inject(s_env, s_thiz, ke_obj);
              fprintf(stderr, "[key-inject] DOWN %d\n", kc);
              ke_state = 1;
            }
            fclose(kf);
            unlink("/dev/shm/u4_key");
          }
        }
      }
      /* advance the frame snapshot even while a tap injection is in
       * flight — the tap only owns the touch channel below and must never
       * disturb B/skill button state or steal a gamepad drag. */
      U4PadState pad_snap = u4_pad_snapshot();
      /* physical touchscreen: highest-priority touch-channel owner. The
       * edge FSM freezes the pad's CLICK exactly like a tap does while a
       * finger is down, so a pad press mid-touch replays as a clean BEGAN
       * after release instead of fighting for the channel. */
      U4TouchState touch_snap = u4_touch_snapshot();
      static U4TouchFsm touch_fsm;
      float touch_dx = 0, touch_dy = 0;
      int tphase = u4_touch_fsm_step(&touch_fsm, &touch_snap, &touch_dx,
                                     &touch_dy);
      int touch_active = tphase == U4_BEGAN || tphase == U4_HELD;
      if (tap_hold > 0 || touch_active) {
        /* freeze the physical CLICK while a tap owns the touch channel —
         * hide its down level and leave its press edge pending, so a pad
         * press/release mid-tap replays as a proper BEGAN once the tap
         * ends instead of surfacing as an orphan HELD/ENDED. B and the
         * skill keys keep updating normally. */
        pad_snap.press[U4_CLICK] = g_frame.press[U4_CLICK];
        pad_snap.down[U4_CLICK] = 0;
      }
      u4_pad_next_frame(&g_frame, pad_snap);
      if (g_frame.phase[U4_CANCEL] == U4_BEGAN)
        u4_cancel_pending = 1;
      {
        static int pad_dbg = -1;
        if (pad_dbg < 0) {
          const char *dbg = getenv("U4_INDBG");
          pad_dbg = dbg && atoi(dbg) != 0;
        }
        if (pad_dbg)
          for (int i = 0; i < U4_ACTIONS; ++i)
            if (g_frame.phase[i] == U4_BEGAN)
              fprintf(stderr, "[PAD] %s @%.0f,%.0f\n", u4_pad_names[i],
                      g_frame.x, g_frame.y);
      }
      if (tap_hold == 0 && !touch_active) {
        /* the touch channel's driver priority is A-click > dpad/left-
         * stick walk. In walk mode (plugin-confirmed virtual joystick
         * scene) the pad's left stick and dpad synthesize the joystick
         * drag BEGAN -> MOVED/STATIONARY -> ENDED; the cursor then
         * tracks the right stick alone (see gamepad_evdev.c). A click or
         * a landing tap file preempts the drag: one ENDED frame first,
         * then the click BEGAN is re-emitted so the press edge is never
         * lost. (A physical touch preempts everything — see below.) */
        static int walk_on = 0, click_pending = 0, walk_cfg = 0;
        static float jx = 83.f, jy = 73.f, jr = 40.f;
        if (!walk_cfg) {
          walk_cfg = 1;
          jx = (float)u4_config_float("input", "joy_x", 83.0);
          jy = (float)u4_config_float("input", "joy_y", 73.0);
          jr = (float)u4_config_float("input", "joy_r", 40.0);
        }
        /* dpad-camera owns the hat in 3D scenes — the walk drag then
         * comes from the left stick alone (policy in pad_frame.c). */
        float wx = u4_walk_axis(g_frame.stick_lx, g_frame.hat_x,
                                u4_dpad_cam_active);
        float wy = u4_walk_axis(g_frame.stick_ly, g_frame.hat_y,
                                u4_dpad_cam_active);
        float wmag = sqrtf(wx * wx + wy * wy);
        if (wmag > 1) { wx /= wmag; wy /= wmag; }
        int walk_input = wmag > 0.3f;
        int clicky = g_frame.phase[U4_CLICK] != U4_IDLE;
        if (walk_on && clicky) {
          u4_vi_state = U4_ENDED;
          walk_on = 0;
          click_pending = 1;
          u4_vi_dx = u4_vi_dy = 0;
        } else if (click_pending) {
          click_pending = 0;
          u4_vi_state = U4_BEGAN;
          u4_vi_x = g_frame.x;
          u4_vi_y = sonic_screen_h - 1 - g_frame.y;
          u4_vi_dx = u4_vi_dy = 0;
        } else if (clicky) {
          u4_vi_state = g_frame.phase[U4_CLICK];
          u4_vi_x = g_frame.x;
          /* The crosshair uses framebuffer pixels from the top; Unity
           * GetTouch and mousePosition use pixels from the bottom. */
          u4_vi_y = sonic_screen_h - 1 - g_frame.y;
          u4_vi_map(g_frame.dx, -g_frame.dy, &u4_vi_dx, &u4_vi_dy);
        } else if (walk_input && u4_walk_enabled()) {
          if (!walk_on) {
            if (!u4_walk_now) u4_walk_now = u4_probe_walk_mode();
            if (u4_walk_now) {
              walk_on = 1;
              u4_vi_state = U4_BEGAN;
              u4_vi_x = jx;
              u4_vi_y = jy;
              u4_vi_dx = u4_vi_dy = 0;
            }
          } else {
            /* in the joystick's bottom-left coordinates up is +y, while
             * the stick's ly is negative when pushed up — negate wy. wx
             * needs no flip (right is +x in both). */
            float nx = jx + wx * jr, ny = jy - wy * jr;
            u4_vi_state = U4_HELD;
            u4_vi_dx = nx - u4_vi_x;
            u4_vi_dy = ny - u4_vi_y;
            u4_vi_x = nx;
            u4_vi_y = ny;
          }
        } else if (walk_on) {
          u4_vi_state = U4_ENDED;
          walk_on = 0;
          u4_vi_dx = u4_vi_dy = 0;
        } else {
          u4_vi_state = U4_IDLE;
          u4_vi_x = g_frame.x;
          u4_vi_y = sonic_screen_h - 1 - g_frame.y;
          u4_vi_dx = u4_vi_dy = 0;
        }
      }
      if (tphase != U4_IDLE) {
        /* Physical touch drives BOTH input surfaces, mirroring the tap
         * pump's proven conventions: the icall channel (GetTouch /
         * mousePosition / Mouse0) gets the framebuffer->bottom flip the
         * pad-click path uses, and the Java-Activity MotionEvent gets
         * the raw top-left coordinates + DOWN/MOVE/UP edges. STRICT
         * single-frame edges; the pad resumes (cursor + pending CLICK
         * replay) the frame after ENDED. */
        u4_vi_state = tphase;
        u4_vi_x = touch_snap.x;
        u4_vi_y = sonic_screen_h - 1 - touch_snap.y;
        u4_vi_map(touch_dx, -touch_dy, &u4_vi_dx, &u4_vi_dy);
        if (s_inject && me_obj) {
          u4_me_x = touch_snap.x;
          u4_me_y = touch_snap.y;
          if (tphase == U4_BEGAN) {
            u4_me_action = 0; /* ACTION_DOWN */
            u4_me_down_time = u4_monotonic_ms();
            if (s_focus) s_focus(s_env, s_thiz, 1);
          } else {
            u4_me_action = tphase == U4_HELD ? 2 /* MOVE */ : 1 /* UP */;
          }
          unsigned char ir = s_inject(s_env, s_thiz, me_obj);
          (void)ir;
          static int tlog = 0;
          if (tlog++ < 24)
            fprintf(stderr, "[touch] phase=%d (%.0f,%.0f) inject=%d\n",
                    tphase, touch_snap.x, touch_snap.y, ir);
        }
      }
      if (s_inject && me_obj) {
        /* UnitySendMessage channel — echo "Obj|Method" > /dev/shm/u4_msg
         * calls any C# handler directly (NGUI OnClick etc.). */
        if (s_unity_sendmsg) {
          FILE *mf = fopen("/dev/shm/u4_msg", "r");
          if (mf) {
            char line[256] = {0};
            if (fgets(line, sizeof line, mf)) {
              char *bar = strchr(line, '|');
              if (bar) {
                *bar = 0;
                char *meth = bar + 1;
                char *nl = strchr(meth, '\n');
                if (nl) *nl = 0;
                fprintf(stderr, "[usm] UnitySendMessage(\"%s\",\"%s\")\n",
                        line, meth);
                s_unity_sendmsg(line, meth, "");
              }
            }
            fclose(mf);
            unlink("/dev/shm/u4_msg");
          }
        }
        if (tap_hold > 0) {
          /* STRICT single-frame edges — Began exactly 1 frame (2 frames
           * broke press state machines), Stationary 1 frame (not Moved —
           * drag thresholds cancel OnClick), Ended 1 frame, then IDLE. No
           * hover prelude on the touch path. Native side already fired
           * DOWN when the file was read; these three frames send MOVE,
           * MOVE, UP (tap_hold 3 -> 1). */
          u4_vi_state = tap_hold >= 3 ? 1
                      : tap_hold >= 2 ? 2
                      : tap_hold >= 1 ? 3 : 0;
          /* mouse mode keeps TOOL_MOUSE/SOURCE_MOUSE but NO hover
           * prelude — HOVER_MOVE stalled Unity 4.7's renderer. */
          u4_me_action = tap_hold > 1 ? 2 : 1; /* MOVE then UP */
          if (tap_hold == 1) { u4_me_x = tap_x; u4_me_y = tap_y; }
          unsigned char ir = s_inject(s_env, s_thiz, me_obj);
          if (tap_hold == 1) fprintf(stderr, "[tap-inject] UP -> ret=%d\n", ir);
          tap_hold--;
        } else if (g_frame.phase[U4_CLICK] == U4_IDLE && tphase == U4_IDLE) {
          /* do NOT touch u4_vi_state here — the gamepad state machine
           * above owns it when no tap is in flight. Pick the file up only
           * when the physical CLICK is fully idle (and no finger is on
           * the panel) — drag and release frames leave it in place so the
           * tap can't steal the touch channel's coordinates mid-click. */
          FILE *tf = fopen("/dev/shm/u4_tap", "r");
          if (tf) {
            float xx = 0, yy = 0;
            if (fscanf(tf, "%f %f", &xx, &yy) == 2) {
              tap_x = xx; tap_y = yy; tap_hold = 3;
              u4_vi_x = xx; u4_vi_y = yy; u4_vi_dx = 0; u4_vi_dy = 0;
              u4_me_x = xx; u4_me_y = yy; u4_me_action = 0; /* DOWN */
              u4_me_down_time = u4_monotonic_ms();
              /* re-assert focus on every DOWN or InputProcess() drops the
               * queued touches. */
              if (s_focus) s_focus(s_env, s_thiz, 1);
              unsigned char ir0 = s_inject(s_env, s_thiz, me_obj);
              fprintf(stderr, "[tap-inject] DOWN %.0f,%.0f ret=%d\n", xx, yy, ir0);
            }
            fclose(tf);
            unlink("/dev/shm/u4_tap");
          }
        }
      }
      if (s_render) {
        /* bracket nativeRender — this thread IS UnityMain. */
        u4_lvltime_render_begin();
        unsigned char alive = s_render(s_env, s_thiz);
        u4_cancel_pending = 0; /* never let an unconsumed cancel go stale */
        if (alive && u4_lvltime_enabled())
          u4_lvltime_render_end(u4_loaded_level ? u4_loaded_level() : -1,
                                (unsigned long)sonic_frame_for_imports);
        if (alive) {
          if (!ever_rendered)
            fprintf(stderr, "== FIRST nativeRender TRUE (frame=%lu) ==\n",
                    (unsigned long)sonic_frame_for_imports);
          ever_rendered = 1;
          if (sonic_frame_for_imports % 15 == 0) u4_opening_effects();
          if (sonic_frame_for_imports % 30 == 0) u4_particle_pass();
          if (sonic_frame_for_imports % 60 == 0) u4_mb_list_pass();
          /* the TouchManager lazy singleton (getter at libunity+0x5747f8
           * on 4.7 builds) never initializes on its own under the fake
           * environment (flag=0/instance=nil, the touch dispatcher bails
           * at its gate). Call the getter once from this (=UnityMain)
           * thread after the first frame to force construction. */
          {
            static int tm_forced = 0;
            if (!tm_forced) {
              tm_forced = 1;
              void *ub = u4_mod_base("libunity");
              if (ub) {
                void *(*tm_get)(void) = (void *(*)(void))((uintptr_t)ub + 0x5747f8);
                void *tm = tm_get();
                uintptr_t g2 = (uintptr_t)ub + 0xBBaf10;
                fprintf(stderr, "[TOUCHMGR-INIT] getter -> %p flag=%d inst=%p\n",
                        tm, *(unsigned char *)(g2 + 0x5ec),
                        (void *)*(uintptr_t *)(g2 + 0x5e8));
              }
            }
          }
        } else {
          fprintf(stderr,
                  "== nativeRender false (frame=%lu ever=%d pre=%d) ==\n",
                  (unsigned long)sonic_frame_for_imports, ever_rendered,
                  pre_false);
          if (ever_rendered || ++pre_false >= 300) break;
        }
      }
      sonic_frame_for_imports++;
      /* Include Unity render/present time in the 60 Hz frame budget. */
      while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL) == EINTR) {}
    }
  }
  u4_lvltime_quit(); /* stop the sampler before teardown logs */
  u4_partsim_hooks(u4_real_partsim != NULL, u4_real_partplay != NULL,
                   u4_real_partclear != NULL);
  u4_partsim_report("quit"); /* particle-trace final summary */
  u4_audio_stop();
  if (s_pause) s_pause(s_env, s_thiz);
  if (s_done) s_done(s_env, s_thiz);
  return NULL;
}

/* Mono's Android stdio fast path reads the descriptor from a Bionic FILE.
 * The standalone compiler uses host FILEs. Unity sets its own callbacks. */
static int64_t u4_mono_file_size(FILE *fp) {
  struct stat st;
  return fstat(fileno(fp), &st) == 0 ? st.st_size : 0;
}

static int u4_compile_assembly(char *assembly) {
  int (*cli)(int, char **) = (void *)so_find_addr_safe("mono_main");
  void (*dirs)(const char *, const char *) = (void *)so_find_addr_safe("mono_set_dirs");
  void (*maps)(void *, int64_t (*)(FILE *), int (*)(FILE *), void *, void *, void *) =
      (void *)so_find_addr_safe("mono_file_map_override");
  char *managed = realpath("assets/bin/Data/Managed", NULL);
  if (!cli || !dirs || !maps || !managed) return 1;
  maps(NULL, u4_mono_file_size, fileno, NULL, NULL, NULL);
  dirs(managed, managed);
  setenv("MONO_PATH", managed, 1);
  setvbuf(stdout, NULL, _IONBF, 0);
  char *args[] = {"mono", "--runtime=v2.0.50727", "--aot=asmonly,nodebug", assembly, NULL};
  return cli(4, args);
}

int main(int argc, char **argv) {
  setvbuf(stderr, NULL, _IONBF, 0); /* crash-truncated debugPrintf lines */
  u4_lvltime_init(); /* earliest — sampler covers lib loading too */
  u4_partsim_init();
  signal(SIGINT, on_sigint);
  signal(SIGTERM, on_sigint);
  signal(SIGHUP, SIG_IGN);
  { sigset_t ss; sigemptyset(&ss); sigaddset(&ss, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &ss, NULL); } /* mask beats internal senders */ /* Unity watchdog SIGHUPs "trapped" threads — the
   * engine is just slow-loading assets on 1GB hw; ignore the execution */
  {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
  }

  const char *gamedir = argc > 1 ? argv[1] : ".";
  if (chdir(gamedir) != 0)
    fatal_error("chdir(%s): %s", gamedir, strerror(errno));
  fprintf(stderr, "u4loader: game dir %s (plugin: %s)\n", gamedir,
          u4_plugin_impl.name ? u4_plugin_impl.name : "(generic)");

  /* 0. game.ini */
  if (u4_config_init(gamedir) != 0)
    fprintf(stderr, "u4loader: game.ini parse failed (continuing with env defaults)\n");
  u4_cpuinfo_init(); /* before any guest lib: their NEON probes run in ctors */
  u4_paths_init(); /* before android_shim_init: activity paths + JNI answers */

#if U4_HAVE_DMABUF
  /* [display] hardware self-test (U4_DMABUF_SELFTEST=1): runs GBM+EGL+
   * DMA-BUF export on the render node BEFORE any engine/window work and
   * exits — a standalone probe for new devices. */
  {
    extern int u4_dmabuf_selftest_maybe(void);
    int st = u4_dmabuf_selftest_maybe();
    if (st >= 0) return st; /* 0 = PASS, 1 = FAIL */
  }
#endif

  /* 1. fake android environment (also SDL_Init + gamepad) */
  int compile = argc >= 3 && strcmp(argv[2], "--aot-assembly") == 0;
  if (compile && (argc != 4 || argv[3][0] == '-' || access(argv[3], R_OK)))
    fatal_error("Usage: u4loader GAME_DIR --aot-assembly PATH_TO_DLL");
  struct android_app *app = NULL;
  if (!compile) {
    app = android_shim_init();
    if (!app) fatal_error("android_shim_init failed");
    if (egl_shim_create_window() != 0) fatal_error("egl_shim_create_window failed");
    android_shim_center_cursor();
  }

  /* 2. load the library chain, chaining symbol snapshots.
   * Order matters: libunity imports the ARM unwinder (_Unwind_*) which
   * lives in the host libgcc (linked into the loader and exported
   * through the bionic shim table), so a single clean pass per library
   * works. */
  extern DynLibFunction u4_framework_overrides[];
  extern const int u4_framework_overrides_count;
  extern DynLibFunction u4_bionic_shims[];
  extern const int u4_bionic_shims_count;
  extern DynLibFunction u4_pthread_table[];
  extern const int u4_pthread_count;

  /* base = framework shims + bionic shims + pthread ABI bridge.
   * CRITICAL: pthread sync must go through the bridge — dlsym fallback
   * to glibc pthread on bionic-layout objects deadlocks. */
  DynLibFunction *t1 = merge_tables(u4_framework_overrides, u4_framework_overrides_count,
                                    u4_bionic_shims, u4_bionic_shims_count);
  DynLibFunction *base = merge_tables(t1, u4_framework_overrides_count + u4_bionic_shims_count,
                                      u4_pthread_table, u4_pthread_count);
  free(t1);
  int base_n = u4_framework_overrides_count + u4_bionic_shims_count + u4_pthread_count;

  load_stage("lib/armeabi-v7a/libmono.so", HEAP_MB_MONO, base, base_n);
  if (compile) return u4_compile_assembly(argv[3]);
  int mono_n = 0;
  DynLibFunction *mono_tbl = so_snapshot_symbols(&mono_n);
  so_free_temp(); /* snapshots point into the live PT_LOAD segments */
  u4_install_mono_loggers(mono_tbl, mono_n); /* BEFORE unity resolves against it */
  { /* grab reflection APIs from libmono for the AddComponent path */
    u4_mono_refltype = (void *(*)(const char *, void *))(void *)
        u4_find_unity_sym(mono_tbl, mono_n, "mono_reflection_type_from_name");
    u4_mono_domget = (void *(*)(void))(void *)
        u4_find_unity_sym(mono_tbl, mono_n, "mono_domain_get");
    u4_mono_strnew = (void *(*)(void *, const char *))(void *)
        u4_find_unity_sym(mono_tbl, mono_n, "mono_string_new");
    fprintf(stderr, "[mono] refl=%p domget=%p\n",
            (void *)u4_mono_refltype, (void *)u4_mono_domget);
  }
  fprintf(stderr, "== libmono snapshot: %d symbols ==\n", mono_n);
  DynLibFunction *prov_unity0 = merge_tables(base, base_n, mono_tbl, mono_n);

  free(base);

  load_stage("lib/armeabi-v7a/libunity.so", HEAP_MB_UNITY, prov_unity0,
             base_n + mono_n);
  /* cook cache: pattern-hooks libunity's CookCollisionMesh now, while
   * text_base/text_size still describe libunity (load_stage for
   * libmain below overwrites them) */
  u4_collider_cache_install();
  /* prewarm guard: same pattern-hook window for the Shuriken
   * StartAndFastForward call site (diagnostics always, bypass only
   * under [particles] skip_prewarm) */
  u4_prewarm_guard_install();
  uintptr_t unity_jni_onload = so_find_addr_safe("JNI_OnLoad"); /* libunity's — current module */

  int unity_n = 0;
  DynLibFunction *unity_tbl = so_snapshot_symbols(&unity_n);
  so_free_temp();
  fprintf(stderr, "== libunity snapshot: %d symbols ==\n", unity_n);
  s_unity_sendmsg = (void (*)(const char *, const char *, const char *))
      u4_find_unity_sym(unity_tbl, unity_n, "UnitySendMessage");
  fprintf(stderr, "== UnitySendMessage = %p ==\n", (void *)s_unity_sendmsg);
  DynLibFunction *prov_main = merge_tables(prov_unity0, base_n + mono_n,
                                           unity_tbl, unity_n);
  free(prov_unity0);
  load_stage("lib/armeabi-v7a/libmain.so", HEAP_MB_MAIN, prov_main,
             base_n + mono_n + unity_n);
  free(prov_main);
  so_free_temp();

  extern void u4_register_game_symbols(int, DynLibFunction *, int);
  u4_register_game_symbols(0, mono_tbl, mono_n);
  u4_register_game_symbols(1, unity_tbl, unity_n);
  fprintf(stderr, "== game symbols registered (mono %d + unity %d) ==\n", mono_n, unity_n);
  u4_patch_all_gots(); /* rebind signal/cancel imports to shims */

  /* 3. Pre-run the JNI_OnLoad chain from the main thread BEFORE the glue
   * thread spawns: libmain's JNI_OnLoad -> libunity's JNI_OnLoad properly
   * stores the JavaVM singleton through its own code path (a raw write
   * to the bss cache missed the GOT indirection). This unblocked
   * FindClass(NativeLoader)+RegisterNatives. */
  ANativeActivity *activity = android_shim_get_activity();

  /* libmain's JNI_OnLoad drives the whole registration chain (NativeLoader +
   * the UnityPlayer natives + the audio backend) — pre-run it before
   * the glue thread spawns so the JavaVM singleton is stored properly. */
  uintptr_t jni_on_load = so_find_addr_safe("JNI_OnLoad"); /* libmain's */
  if (jni_on_load) {
    int (*fn)(void *, void *) = (int (*)(void *, void *))jni_on_load;
    int r = fn(activity->vm, NULL);
    fprintf(stderr, "== JNI_OnLoad(libmain) returned 0x%x ==\n", r);
  }
  if (unity_jni_onload) {
    int (*fn)(void *, void *) = (int (*)(void *, void *))unity_jni_onload;
    int r = fn(activity->vm, NULL);
    fprintf(stderr, "== JNI_OnLoad(libunity) returned 0x%x ==\n", r);
  }

  uintptr_t na_on_create = so_find_addr_safe("ANativeActivity_onCreate");
  fprintf(stderr, "== ANativeActivity_onCreate = %p ==\n", (void *)na_on_create);
  if (!na_on_create)
    fatal_error("ANativeActivity_onCreate not found in libmain.so");
  if (!u4_skip_oncreate()) {

  void (*on_create)(ANativeActivity *, void *, size_t) =
      (void (*)(ANativeActivity *, void *, size_t))na_on_create;
  /* pass vm/env — the watchdog thread created here appears to consume
   * them (registration stalls without it) */
  void (*oc4)(ANativeActivity *, void *, void *, void *) =
      (void (*)(ANativeActivity *, void *, void *, void *))na_on_create;
  oc4(activity, activity->vm, activity->env, (void *)0x1001);
  } else {
    fprintf(stderr, "== ANativeActivity_onCreate SKIPPED (UnityPlayer path) ==\n");
  }

  /* ---- Drive the UnityPlayer JNI lifecycle ourselves (Java side emulation).
   * Unity 4.7: libmain only provides input-queue/watchdog helpers; the
   * engine is driven by com.unity3d.player.UnityPlayer (classes.dex)
   * calling the registered natives in order. Pointers come from the
   * RegisterNatives capture via jni_shim_find_native(). ---- */
  extern void *jni_shim_find_native(const char *);
  void *env = activity->env;
  extern void *jni_shim_make_str(const char *);
  static char thiz_storage[16];
  void *thiz = (void *)thiz_storage; /* legal fake object (vtable
                                       * installed on first use) */
  { thiz = u4_make_fake_obj(thiz_storage, 16); }

  void (*f_native_file)(void *, void *, void *) =
      (void (*)(void *, void *, void *))jni_shim_find_native("nativeFile");
  void (*f_native_init_www)(void *, void *, void *) =
      (void (*)(void *, void *, void *))jni_shim_find_native("nativeInitWWW");
  void (*f_recreate_gfx)(void *, void *, void *) =
      (void (*)(void *, void *, void *))jni_shim_find_native("nativeRecreateGfxState");
  void (*f_resize)(void *, void *, int, int, int, int) =
      (void (*)(void *, void *, int, int, int, int))jni_shim_find_native("nativeResize");
  void (*f_resume)(void *, void *) =
      (void (*)(void *, void *))jni_shim_find_native("nativeResume");
  unsigned char (*f_render)(void *, void *) =
      (unsigned char (*)(void *, void *))jni_shim_find_native("nativeRender");
  fprintf(stderr, "== natives: file=%p www=%p gfx=%p resize=%p resume=%p render=%p ==\n",
          (void*)f_native_file, (void*)f_native_init_www,
          (void*)f_recreate_gfx, (void*)f_resize, (void*)f_resume, (void*)f_render);

  /* exact order from the game's UnityPlayer.java (jadx):
   * nativeFile -> initJni(context) -> nativeInitWWW -> nativeRecreateGfxState
   * -> nativeResize -> nativeSetDefaultDisplay -> nativeResume -> render loop */
  void (*f_init_jni)(void *, void *, void *) =
      (void (*)(void *, void *, void *))jni_shim_find_native("initJni");
  void (*f_set_display)(void *, void *, int) =
      (void (*)(void *, void *, int))jni_shim_find_native("nativeSetDefaultDisplay");
  fprintf(stderr, "== extra natives: initJni=%p setDisplay=%p ==\n",
          (void *)f_init_jni, (void *)f_set_display);
  if (f_native_file) {
    /* the engine opens its data through the apk path handed here;
     * [game] apk names it (relative to the game dir by default). The
     * engine requires an ABSOLUTE path — a relative one derails its
     * internal data-path bookkeeping (early exit(1) in libunity). */
    const char *apk = u4_config_str("game", "apk", "game_core.apk");
    char apk_path[1024];
    snprintf(apk_path, sizeof apk_path, "%s", apk);
    char *abs = realpath(apk_path, NULL);
    if (abs) {
      snprintf(apk_path, sizeof apk_path, "%s", abs);
      free(abs);
    }
    fprintf(stderr, "[game] apk path %s\n", apk_path);
    f_native_file(env, thiz, jni_shim_make_str(apk_path));
  }
  if (f_init_jni) f_init_jni(env, thiz, thiz); /* Context */
  if (f_native_init_www) f_native_init_www(env, thiz, thiz); /* WWW.class */
  if (f_set_display) f_set_display(env, thiz, 0);
  u4_audio_start(env);
  fprintf(stderr, "== UnityPlayer lifecycle fired, entering render loop ==\n");
  sonic_game_started = 1;

  /* render loop on its own thread (Java: this.a.start()) — init thread
   * and render thread must differ (Unity per-thread state / EGL
   * ownership) */
  s_render = f_render; s_env = env; s_thiz = thiz;
  s_gfx = f_recreate_gfx; s_resize = f_resize; s_resume = f_resume;
  s_focus = (void (*)(void *, void *, int))jni_shim_find_native("nativeFocusChanged");
  s_pause = (void (*)(void *, void *))jni_shim_find_native("nativePause");
  s_done = (void (*)(void *, void *))jni_shim_find_native("nativeDone");
  u4_pad_start(sonic_screen_w, sonic_screen_h);
  u4_touch_start(sonic_screen_w, sonic_screen_h);
  pthread_t render_thread;
  pthread_create(&render_thread, NULL, u4_render_thread, NULL);
  {
    while (!g_exit && !app->destroyRequested) {
      usleep(50 * 1000);
      const Uint8 *ks = SDL_GetKeyboardState(NULL);
      if ((ks[SDL_SCANCODE_L] || ks[SDL_SCANCODE_R]) && ks[SDL_SCANCODE_ESCAPE])
        break;
    }
  }
  g_exit = 1; pthread_join(render_thread, NULL);
  fprintf(stderr, "== shutting down ==\n");
  u4_collider_cache_report();
  u4_prewarm_guard_report();
  android_shim_cleanup();
  fprintf(stderr, "== bye ==\n");
  return 0;
}
