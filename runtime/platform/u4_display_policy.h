/*
 * u4_display_policy.h -- display-backend selection planner (pure logic).
 *
 * The planner turns ([display] backend + env + compile-time availability)
 * into an ordered fallback list. It has ZERO SDL/EGL/DRM dependencies so
 * the same unit builds and runs on the host test binary (see
 * tests/display_backend_test.c) and inside the loader.
 *
 * Compile-time availability comes from the Makefile VIDEO_BACKEND switch:
 *   make VIDEO_BACKEND=all    -> -DU4_HAVE_SDL2=1 -DU4_HAVE_DMABUF=1
 *   make VIDEO_BACKEND=sdl2   -> -DU4_HAVE_SDL2=1 -DU4_HAVE_DMABUF=0
 *   make VIDEO_BACKEND=dmabuf -> -DU4_HAVE_SDL2=0 -DU4_HAVE_DMABUF=1
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_DISPLAY_POLICY_H
#define U4_DISPLAY_POLICY_H

/* Compile flags default to 1 so un-configured builds (host tests) keep
 * both families selectable through the request fields below. */
#ifndef U4_HAVE_SDL2
#define U4_HAVE_SDL2 1
#endif
#ifndef U4_HAVE_DMABUF
#define U4_HAVE_DMABUF 1
#endif

typedef enum {
  U4_DISP_NONE = 0,
  U4_DISP_SDL2,         /* SDL2 auto video driver (Wayland/X11/KMSDRM) */
  U4_DISP_SDL2_X11,     /* SDL2 forced x11 */
  U4_DISP_SDL2_WAYLAND, /* SDL2 forced wayland */
  U4_DISP_SDL2_KMSDRM,  /* SDL2 forced kmsdrm */
  U4_DISP_KMSDRM,       /* native DRM/KMS + GBM DMA-BUF direct plane scanout */
  U4_DISP_DMABUF_IPC,   /* render-node GBM + EGL -> DMA-BUF fd over AF_UNIX
                         * SCM_RIGHTS (DivKit / external plane host) */
} u4_disp_kind_t;

typedef struct {
  const char *cfg_backend;   /* [display] backend ("" = not set) */
  const char *env_backend;   /* U4_VIDEO_BACKEND ("" = not set, wins over cfg) */
  const char *env_wayland;   /* WAYLAND_DISPLAY value */
  const char *env_display;   /* DISPLAY value */
  const char *dmabuf_socket; /* U4_DMABUF_SOCKET or [display] dmabuf_socket */
  int have_dmabuf;           /* compile flag U4_HAVE_DMABUF */
  int have_sdl2;             /* compile flag U4_HAVE_SDL2 */
  int strict;                /* [display] strict_backend / U4_VIDEO_STRICT */
} u4_disp_req_t;

/* Fill out[0..3] with the ordered fallback chain and return its length
 * (0 = nothing compiled in / strict failure -> caller gives up). Entries
 * not compiled in are filtered out and duplicates removed. */
int u4_disp_plan(const u4_disp_req_t *req, u4_disp_kind_t out[4]);

/* Stable name for logs ("auto", "dmabuf", "sdl2-wayland", ...). */
const char *u4_disp_kind_name(u4_disp_kind_t k);

/* Convenience: gather the request from env + game.ini and run the planner.
 * req_name (optional) receives the effective requested backend name.
 * Still SDL/EGL/DRM-free (getenv + u4_config only). */
int u4_display_env_plan(u4_disp_kind_t out[4], const char **req_name);

/* 1 when SDL_INIT_VIDEO should be raised at android_shim SDL_Init time:
 * SDL2 compiled in AND the first plan entry is an SDL2 backend (native
 * backends init video lazily only if the fallback reaches SDL2). */
int u4_display_wants_sdl_video(void);

#endif
