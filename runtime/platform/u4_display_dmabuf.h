/*
 * u4_display_dmabuf.h -- native GBM/EGL/DRM display backends.
 *
 * Two modes (u4_disp_kind_t):
 *   U4_DISP_KMSDRM    direct KMS scanout: GBM surface + EGL window surface
 *                     + drmModeSetCrtc/PageFlip on the display card.
 *   U4_DISP_DMABUF_IPC render-node GBM + EGL, 3-buffer DMA-BUF ring pushed
 *                     as fds over an AF_UNIX socket (SCM_RIGHTS) — for a
 *                     DivKit-style external hardware-plane host. Zero DRM
 *                     master, zero Wayland/X11.
 *
 * libgbm.so.1 / libdrm.so.2 / libEGL.so.1 are dlopen'd at runtime — the
 * loader gains NO new link-time dependencies (lib/ does not ship them).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_DISPLAY_DMABUF_H
#define U4_DISPLAY_DMABUF_H

#include "u4_display_policy.h"

/* Wire message for DMABUF_IPC frames (docs/DMABUF-PROTOCOL.md). */
#define U4_DMABUF_PROTO_VERSION 1
#define U4_DMABUF_FLAG_FENCE_FD 0x1u
typedef struct {
  char magic[4]; /* "U4DB" */
  unsigned int version;
  unsigned int width, height;
  unsigned int fourcc; /* DRM fourcc, host byte order */
  unsigned int stride; /* bytes per row */
  unsigned int offset; /* plane 0 offset in the dmabuf */
  unsigned int modifier_lo, modifier_hi;
  unsigned int frame_seq;
  unsigned int flags; /* U4_DMABUF_FLAG_FENCE_FD */
  unsigned int reserved[5]; /* pad to 64 bytes, must be 0 */
} u4_dmabuf_frame_msg_t;    /* fixed size 64 bytes, no padding */

/* Initialize one of the native backends. Returns 0 on success (the caller
 * stops walking the fallback chain), -1 on failure with every resource
 * already released (the caller falls through to the next backend).
 * w_hint/h_hint are U4_RES-style overrides (0 = unknown); the backend
 * reports the actual framebuffer geometry through out_w/out_h. */
int u4_dmabuf_backend_init(u4_disp_kind_t kind, int w_hint, int h_hint,
                           int *out_w, int *out_h);

/* Idempotent full teardown (also registered via atexit). */
void u4_dmabuf_backend_shutdown(void);

/* Context plumbing for egl_shim (all share one EGL display). */
void *u4_dmabuf_share_root(void);         /* persistent share-root context */
void *u4_dmabuf_create_context(void *share);
int u4_dmabuf_make_current(void *ctx);    /* NULL = release */
void u4_dmabuf_destroy_context(void *ctx);
void *u4_dmabuf_current_context(void);

/* Frame boundary. KMSDRM: eglSwapBuffers + AddFB2 + SetCrtc/PageFlip.
 * DMABUF_IPC: flush (+ native-fence fd when available, else glFinish) +
 * sendmsg(SCM_RIGHTS) + advance the ring. */
void u4_dmabuf_present(void);
int u4_dmabuf_swap_interval(int interval);
void *u4_dmabuf_proc_address(const char *name);

/* Redirect target for glBindFramebuffer(0) in gl_hooks: the FBO of the
 * active DMABUF_IPC ring slot (0 for KMSDRM/SDL — FBO 0 is the window). */
unsigned u4_dmabuf_default_fbo(void);

/* Active backend name for logs ("" when not initialized). */
const char *u4_dmabuf_active_name(void);

/* Hardware self-test (U4_DMABUF_SELFTEST=1): GBM+EGL+640x480 BO+FBO+clear
 * readback+dmabuf export, optionally 3 frames to U4_DMABUF_SOCKET.
 * Returns 0 pass, -1 fail. */
int u4_dmabuf_selftest(void);

/* Returns -1 when the selftest was not requested; otherwise it ran and
 * the value is the process exit code (0 = PASS, 1 = FAIL). */
int u4_dmabuf_selftest_maybe(void);

#endif
