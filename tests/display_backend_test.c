/*
 * display_backend_test.c -- u4_disp_plan selection matrix (host test).
 *
 * Covers: auto/dmabuf/kmsdrm/wayland/x11/sdl2, socket priority,
 * env-over-config precedence, strict mode, compile-time filtering
 * (have_dmabuf=0 / have_sdl2=0) and dedup.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "u4_display_policy.h"

static int failures;

static void check_int(const char *what, long got, long want) {
  int ok = got == want;
  printf("%-56s %s (got %ld, want %ld)\n", what, ok ? "ok" : "FAIL", got, want);
  if (!ok) failures++;
}

static void check_plan(const char *what, const u4_disp_req_t *req,
                       const u4_disp_kind_t *want, int want_n) {
  u4_disp_kind_t got[4] = {U4_DISP_NONE, U4_DISP_NONE, U4_DISP_NONE, U4_DISP_NONE};
  int got_n = u4_disp_plan(req, got);
  printf("%-56s ", what);
  int ok = got_n == want_n;
  if (ok)
    for (int i = 0; i < want_n; i++)
      if (got[i] != want[i]) ok = 0;
  printf("%s (got n=%d:", ok ? "ok" : "FAIL", got_n);
  for (int i = 0; i < got_n; i++)
    printf(" %s", u4_disp_kind_name(got[i]));
  printf(")\n");
  if (!ok) failures++;
}

/* request with everything off except the two compile flags */
static u4_disp_req_t base_req(void) {
  u4_disp_req_t r;
  memset(&r, 0, sizeof r);
  r.have_dmabuf = 1;
  r.have_sdl2 = 1;
  return r;
}

int main(void) {
  u4_disp_req_t r;
  u4_disp_kind_t p[4];

  /* ---- auto ---- */
  r = base_req();
  r.dmabuf_socket = "/tmp/sock";
  check_plan("auto + socket + dmabuf", &r,
             (u4_disp_kind_t[]){U4_DISP_DMABUF_IPC, U4_DISP_SDL2}, 2);

  r = base_req(); /* headless: no WAYLAND_DISPLAY / DISPLAY */
  check_plan("auto + headless + dmabuf", &r,
             (u4_disp_kind_t[]){U4_DISP_KMSDRM, U4_DISP_SDL2_KMSDRM, U4_DISP_SDL2}, 3);

  r = base_req();
  r.env_wayland = "wayland-0";
  check_plan("auto + wayland compositor", &r, (u4_disp_kind_t[]){U4_DISP_SDL2}, 1);

  r = base_req();
  r.env_display = ":0";
  check_plan("auto + X11 display", &r, (u4_disp_kind_t[]){U4_DISP_SDL2}, 1);

  r = base_req();
  r.have_dmabuf = 0;
  check_plan("auto + have_dmabuf=0 (headless)", &r, (u4_disp_kind_t[]){U4_DISP_SDL2}, 1);

  r = base_req();
  r.have_sdl2 = 0;
  check_plan("auto + have_sdl2=0", &r, (u4_disp_kind_t[]){U4_DISP_KMSDRM}, 1);

  r = base_req();
  r.have_dmabuf = 0;
  r.have_sdl2 = 0;
  check_plan("auto + nothing compiled in", &r, (u4_disp_kind_t[]){}, 0);

  r = base_req();
  r.dmabuf_socket = "/tmp/sock";
  r.have_dmabuf = 0;
  check_plan("auto + socket + have_dmabuf=0", &r, (u4_disp_kind_t[]){U4_DISP_SDL2}, 1);

  /* ---- dmabuf ---- */
  r = base_req();
  r.env_backend = "dmabuf";
  r.dmabuf_socket = "/tmp/sock";
  check_plan("dmabuf + socket", &r,
             (u4_disp_kind_t[]){U4_DISP_DMABUF_IPC, U4_DISP_SDL2}, 2);
  r.strict = 1;
  check_plan("dmabuf + socket + strict", &r, (u4_disp_kind_t[]){U4_DISP_DMABUF_IPC}, 1);

  r = base_req();
  r.env_backend = "dmabuf";
  check_plan("dmabuf without socket", &r,
             (u4_disp_kind_t[]){U4_DISP_KMSDRM, U4_DISP_SDL2_KMSDRM, U4_DISP_SDL2}, 3);
  r.strict = 1;
  check_plan("dmabuf without socket + strict", &r, (u4_disp_kind_t[]){U4_DISP_KMSDRM}, 1);

  r = base_req();
  r.env_backend = "dmabuf";
  r.have_dmabuf = 0;
  check_plan("dmabuf + have_dmabuf=0 -> sdl2-kmsdrm net", &r,
             (u4_disp_kind_t[]){U4_DISP_SDL2_KMSDRM, U4_DISP_SDL2}, 2);

  /* ---- kmsdrm ---- */
  r = base_req();
  r.cfg_backend = "kmsdrm";
  check_plan("kmsdrm (cfg)", &r,
             (u4_disp_kind_t[]){U4_DISP_KMSDRM, U4_DISP_SDL2_KMSDRM, U4_DISP_SDL2}, 3);
  r.strict = 1;
  check_plan("kmsdrm + strict", &r, (u4_disp_kind_t[]){U4_DISP_KMSDRM}, 1);

  r = base_req();
  r.cfg_backend = "kmsdrm";
  r.env_backend = "wayland"; /* env wins over cfg */
  check_plan("env wayland overrides cfg kmsdrm", &r,
             (u4_disp_kind_t[]){U4_DISP_SDL2_WAYLAND, U4_DISP_SDL2}, 2);

  /* ---- wayland / x11 / sdl2 ---- */
  r = base_req();
  r.env_backend = "WAYLAND"; /* case-insensitive */
  check_plan("wayland (case-insensitive)", &r,
             (u4_disp_kind_t[]){U4_DISP_SDL2_WAYLAND, U4_DISP_SDL2}, 2);
  r.strict = 1;
  check_plan("wayland + strict", &r, (u4_disp_kind_t[]){U4_DISP_SDL2_WAYLAND}, 1);

  r = base_req();
  r.env_backend = "x11";
  check_plan("x11", &r, (u4_disp_kind_t[]){U4_DISP_SDL2_X11, U4_DISP_SDL2}, 2);
  r.strict = 1;
  check_plan("x11 + strict", &r, (u4_disp_kind_t[]){U4_DISP_SDL2_X11}, 1);

  r = base_req();
  r.env_backend = "sdl2";
  check_plan("sdl2", &r, (u4_disp_kind_t[]){U4_DISP_SDL2}, 1);

  r = base_req();
  r.env_backend = "sdl2";
  r.have_sdl2 = 0;
  check_plan("sdl2 + have_sdl2=0 -> empty", &r, (u4_disp_kind_t[]){}, 0);

  r = base_req();
  r.env_backend = "wayland";
  r.have_sdl2 = 0;
  check_plan("wayland + have_sdl2=0 -> empty", &r, (u4_disp_kind_t[]){}, 0);

  /* ---- unknown names ---- */
  r = base_req();
  r.env_wayland = "wayland-0";
  r.env_backend = "banana";
  check_plan("unknown -> auto behavior", &r, (u4_disp_kind_t[]){U4_DISP_SDL2}, 1);
  r.strict = 1;
  check_plan("unknown + strict -> empty", &r, (u4_disp_kind_t[]){}, 0);

  /* ---- empty strings behave like unset ---- */
  r = base_req();
  r.env_backend = "";
  r.cfg_backend = "";
  r.dmabuf_socket = "";
  check_plan("empty strings = unset (auto, headless)", &r,
             (u4_disp_kind_t[]){U4_DISP_KMSDRM, U4_DISP_SDL2_KMSDRM, U4_DISP_SDL2}, 3);

  /* ---- u4_display_env_plan: env + config wiring ---- */
  unsetenv("U4_VIDEO_BACKEND");
  unsetenv("U4_DMABUF_SOCKET");
  unsetenv("U4_VIDEO_STRICT");
  unsetenv("U4_DISPLAY_BACKEND");
  unsetenv("U4_DISPLAY_DMABUF_SOCKET");
  setenv("WAYLAND_DISPLAY", "wayland-test", 1);
  unsetenv("DISPLAY");
  {
    const char *req_name = NULL;
    int n = u4_display_env_plan(p, &req_name);
    check_int("env_plan: wayland present -> [SDL2] count", n, 1);
    check_int("env_plan: first is SDL2", p[0], U4_DISP_SDL2);
    check_int("env_plan: req name is auto", strcmp(req_name ? req_name : "", "auto") == 0, 1);
  }
  setenv("U4_DMABUF_SOCKET", "/tmp/u4t.sock", 1);
  {
    int n = u4_display_env_plan(p, NULL);
    check_int("env_plan: socket -> IPC first", p[0] == U4_DISP_DMABUF_IPC, 1);
    check_int("env_plan: socket -> count 2", n, 2);
  }
  unsetenv("U4_DMABUF_SOCKET");
  setenv("U4_DISPLAY_BACKEND", "x11", 1); /* generic U4_<SECTION>_<KEY> */
  {
    u4_display_env_plan(p, NULL);
    check_int("env_plan: U4_DISPLAY_BACKEND=x11 honored", p[0] == U4_DISP_SDL2_X11, 1);
  }
  setenv("U4_VIDEO_BACKEND", "kmsdrm", 1);
  {
    u4_display_env_plan(p, NULL);
    check_int("env_plan: U4_VIDEO_BACKEND wins over config", p[0] == U4_DISP_KMSDRM, 1);
  }
  setenv("U4_VIDEO_STRICT", "1", 1);
  {
    int n = u4_display_env_plan(p, NULL);
    check_int("env_plan: strict trims the chain", n, 1);
  }
  setenv("U4_VIDEO_STRICT", "0", 1);
  {
    int n = u4_display_env_plan(p, NULL);
    check_int("env_plan: strict=0 restores chain", n, 3);
  }
  unsetenv("U4_VIDEO_STRICT");
  unsetenv("U4_VIDEO_BACKEND");
  unsetenv("U4_DISPLAY_BACKEND");
  unsetenv("WAYLAND_DISPLAY");

  /* ---- name helper ---- */
  check_int("kind name sdl2-wayland",
            strcmp(u4_disp_kind_name(U4_DISP_SDL2_WAYLAND), "sdl2-wayland") == 0, 1);

  printf(failures ? "display_backend_test: %d FAILURES\n"
                  : "display_backend_test: all ok\n",
         failures);
  return failures ? 1 : 0;
}
