/*
 * u4_display_policy.c -- display-backend selection planner (pure logic).
 *
 * See u4_display_policy.h. No SDL/EGL/DRM includes anywhere in this file.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "u4_display_policy.h"
#include "../config/u4_config.h"

static int nonempty(const char *s) { return s && *s; }

static int name_is(const char *s, const char *lit) {
  return nonempty(s) && strcasecmp(s, lit) == 0;
}

static int env_on(const char *name) {
  const char *v = getenv(name);
  return v && *v && strcmp(v, "0") != 0 && strcasecmp(v, "false") != 0 &&
         strcasecmp(v, "no") != 0 && strcasecmp(v, "off") != 0;
}

/* append-with-dedup; capacity is fixed at 4 */
static int push(u4_disp_kind_t *list, int n, u4_disp_kind_t k) {
  for (int i = 0; i < n; i++)
    if (list[i] == k) return n;
  if (n < 4) list[n++] = k;
  return n;
}

static int plan_auto(const u4_disp_req_t *req, u4_disp_kind_t *list) {
  int n = 0;
  if (nonempty(req->dmabuf_socket) && req->have_dmabuf) {
    /* DivKit-style host offered a socket: DMA-BUF IPC first, SDL2 as net. */
    n = push(list, n, U4_DISP_DMABUF_IPC);
    n = push(list, n, U4_DISP_SDL2);
  } else if (!nonempty(req->env_wayland) && !nonempty(req->env_display) &&
             req->have_dmabuf) {
    /* Headless: no compositor in sight -> try the direct KMS route, then
     * SDL's own kmsdrm driver, then SDL auto. */
    n = push(list, n, U4_DISP_KMSDRM);
    n = push(list, n, U4_DISP_SDL2_KMSDRM);
    n = push(list, n, U4_DISP_SDL2);
  } else if (req->have_sdl2) {
    n = push(list, n, U4_DISP_SDL2);
  } else if (req->have_dmabuf) {
    n = push(list, n, U4_DISP_KMSDRM);
  }
  return n;
}

int u4_disp_plan(const u4_disp_req_t *req, u4_disp_kind_t out[4]) {
  if (!req || !out) return 0;

  const char *name =
      nonempty(req->env_backend) ? req->env_backend
                                 : (nonempty(req->cfg_backend) ? req->cfg_backend : "auto");
  int strict = req->strict;

  u4_disp_kind_t list[4];
  int n = 0;

  if (name_is(name, "auto")) {
    n = plan_auto(req, list);
  } else if (name_is(name, "dmabuf")) {
    if (nonempty(req->dmabuf_socket)) {
      n = push(list, n, U4_DISP_DMABUF_IPC);
      if (!strict) n = push(list, n, U4_DISP_SDL2);
    } else {
      n = push(list, n, U4_DISP_KMSDRM);
      if (!strict) {
        n = push(list, n, U4_DISP_SDL2_KMSDRM);
        n = push(list, n, U4_DISP_SDL2);
      }
    }
  } else if (name_is(name, "kmsdrm")) {
    n = push(list, n, U4_DISP_KMSDRM);
    if (!strict) {
      n = push(list, n, U4_DISP_SDL2_KMSDRM);
      n = push(list, n, U4_DISP_SDL2);
    }
  } else if (name_is(name, "wayland")) {
    n = push(list, n, U4_DISP_SDL2_WAYLAND);
    if (!strict) n = push(list, n, U4_DISP_SDL2);
  } else if (name_is(name, "x11")) {
    n = push(list, n, U4_DISP_SDL2_X11);
    if (!strict) n = push(list, n, U4_DISP_SDL2);
  } else if (name_is(name, "sdl2")) {
    n = push(list, n, U4_DISP_SDL2);
  } else {
    /* unknown name: caller logs the warning; strict has nothing to run */
    if (!strict) n = plan_auto(req, list);
  }

  /* filter by compile-time availability (re-dedup after drops) */
  u4_disp_kind_t filt[4];
  int m = 0;
  for (int i = 0; i < n; i++) {
    u4_disp_kind_t k = list[i];
    if ((k == U4_DISP_KMSDRM || k == U4_DISP_DMABUF_IPC) && !req->have_dmabuf)
      continue;
    if (k >= U4_DISP_SDL2 && k <= U4_DISP_SDL2_KMSDRM && !req->have_sdl2)
      continue;
    m = push(filt, m, k);
  }

  for (int i = 0; i < m; i++) out[i] = filt[i];
  return m;
}

const char *u4_disp_kind_name(u4_disp_kind_t k) {
  switch (k) {
  case U4_DISP_SDL2: return "sdl2";
  case U4_DISP_SDL2_X11: return "sdl2-x11";
  case U4_DISP_SDL2_WAYLAND: return "sdl2-wayland";
  case U4_DISP_SDL2_KMSDRM: return "sdl2-kmsdrm";
  case U4_DISP_KMSDRM: return "kmsdrm";
  case U4_DISP_DMABUF_IPC: return "dmabuf-ipc";
  default: return "none";
  }
}

int u4_display_env_plan(u4_disp_kind_t out[4], const char **req_name) {
  const char *envb = getenv("U4_VIDEO_BACKEND");
  const char *cfgb = u4_config_str("display", "backend", "");
  const char *sock = getenv("U4_DMABUF_SOCKET");
  if (!sock || !*sock) sock = u4_config_str("display", "dmabuf_socket", "");

  u4_disp_req_t req;
  memset(&req, 0, sizeof req);
  req.cfg_backend = cfgb ? cfgb : "";
  req.env_backend = envb ? envb : "";
  req.env_wayland = getenv("WAYLAND_DISPLAY");
  req.env_display = getenv("DISPLAY");
  req.dmabuf_socket = sock ? sock : "";
  req.have_dmabuf = U4_HAVE_DMABUF;
  req.have_sdl2 = U4_HAVE_SDL2;
  req.strict = env_on("U4_VIDEO_STRICT") ||
               u4_config_bool("display", "strict_backend", 0);

  if (req_name) {
    const char *eff = nonempty(req.env_backend) ? req.env_backend
                      : nonempty(req.cfg_backend) ? req.cfg_backend : "auto";
    *req_name = eff;
  }
  return u4_disp_plan(&req, out);
}

int u4_display_wants_sdl_video(void) {
#if !U4_HAVE_SDL2
  return 0;
#else
  u4_disp_kind_t plan[4];
  int n = u4_display_env_plan(plan, NULL);
  if (n <= 0) return 0;
  return plan[0] != U4_DISP_KMSDRM && plan[0] != U4_DISP_DMABUF_IPC;
#endif
}
