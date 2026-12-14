/*
 * u4_display_dmabuf.c -- native GBM/EGL/DRM display backends.
 *
 * Two modes (see u4_display_dmabuf.h):
 *   U4_DISP_KMSDRM    GBM surface + EGL window surface + drmModeSetCrtc/
 *                     PageFlip direct hardware plane scanout. Verifies DRM
 *                     master BEFORE creating anything, so a compositor
 *                     (Sway/Xorg) holding master makes this backend fail
 *                     cleanly and the caller falls back to SDL2 with zero
 *                     side effects.
 *   U4_DISP_DMABUF_IPC render-node GBM + shared EGL contexts, 3-buffer
 *                     scanout-capable BO ring imported as EGLImages and
 *                     exposed as FBOs; gl_hooks redirects the engine's
 *                     glBindFramebuffer(0) to the active ring slot. Every
 *                     present exports the BO as a DMA-BUF fd and ships it
 *                     over an AF_UNIX socket via SCM_RIGHTS (protocol in
 *                     docs/DMABUF-PROTOCOL.md). Needs neither DRM master
 *                     nor Wayland/X11.
 *
 * libgbm.so.1 / libdrm.so.2 are dlopen'd at runtime (lib/ does not ship
 * them, so the loader gains no link-time deps); libEGL.so.1 is already
 * linked but resolved through the same dlopen handle for uniformity. All
 * struct layouts below are self-contained copies of the ABI-stable
 * libdrm/gbm definitions (checked against mesa/drm + mesa main headers).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <GLES2/gl2.h>

#include "u4_display_dmabuf.h"
#include "../config/u4_config.h"

/* ============ self-contained ABI declarations (drm/gbm/egl) ============ */

/* drm_fourcc.h */
#define U4_DRM_FORMAT_XRGB8888 0x34325258u /* fourcc_code('X','R','2','4') */
#define U4_DRM_FORMAT_ARGB8888 0x34325241u /* fourcc_code('A','R','2','4') */
#define U4_DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL

/* drm_mode.h */
#define U4_DRM_MODE_CONNECTED 1
#define U4_DRM_MODE_TYPE_PREFERRED (1u << 3)
#define U4_DRM_MODE_PAGE_FLIP_EVENT (1u << 0)
#define U4_DRM_MODE_FB_MODIFIERS (1u << 1)

/* gbm.h */
struct u4_gbm_device;
struct u4_gbm_bo;
struct u4_gbm_surface;
union u4_gbm_bo_handle {
  void *ptr;
  int32_t s32;
  uint32_t u32;
  int64_t s64;
  uint64_t u64;
};
#define U4_GBM_BO_USE_SCANOUT (1u << 0)
#define U4_GBM_BO_USE_RENDERING (1u << 2)
#define U4_GBM_BO_USE_LINEAR (1u << 4)

/* xf86drmMode.h (field order/ABI verified against mesa/drm main) */
typedef struct {
  int count_fbs;
  uint32_t *fbs;
  int count_crtcs;
  uint32_t *crtcs;
  int count_connectors;
  uint32_t *connectors;
  int count_encoders;
  uint32_t *encoders;
  uint32_t min_width, max_width;
  uint32_t min_height, max_height;
} u4_drmModeRes;

typedef struct {
  uint32_t clock;
  uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
  uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
  uint32_t vrefresh;
  uint32_t flags;
  uint32_t type;
  char name[32];
} u4_drmModeModeInfo;

typedef struct {
  uint32_t connector_id;
  uint32_t encoder_id;
  uint32_t connector_type;
  uint32_t connector_type_id;
  int connection; /* drmModeConnection */
  uint32_t mmWidth, mmHeight;
  int subpixel; /* drmModeSubPixel */
  int count_modes;
  u4_drmModeModeInfo *modes;
  int count_props;
  uint32_t *props;
  uint64_t *prop_values;
  int count_encoders;
  uint32_t *encoders;
} u4_drmModeConnector;

typedef struct {
  uint32_t encoder_id;
  uint32_t encoder_type;
  uint32_t crtc_id;
  uint32_t possible_crtcs;
  uint32_t possible_clones;
} u4_drmModeEncoder;

typedef struct {
  uint32_t crtc_id;
  uint32_t buffer_id;
  uint32_t x, y;
  uint32_t width, height;
  int mode_valid;
  u4_drmModeModeInfo mode;
  int gamma_size;
} u4_drmModeCrtc;

typedef struct {
  int version;
  void (*vblank_handler)(int fd, unsigned seq, unsigned sec, unsigned usec, void *data);
  void (*page_flip_handler)(int fd, unsigned seq, unsigned sec, unsigned usec, void *data);
} u4_drmEventContext; /* version-2 layout: enough for page-flip events */

/* egl.h / eglext.h subset */
#define U4_EGL_OPENGL_ES_API 0x30A0u
#define U4_EGL_ALPHA_SIZE 0x3021u
#define U4_EGL_BLUE_SIZE 0x3022u
#define U4_EGL_GREEN_SIZE 0x3023u
#define U4_EGL_RED_SIZE 0x3024u
#define U4_EGL_DEPTH_SIZE 0x3025u
#define U4_EGL_STENCIL_SIZE 0x3026u
#define U4_EGL_HEIGHT 0x3056u
#define U4_EGL_WIDTH 0x3057u
#define U4_EGL_NONE 0x3038u
#define U4_EGL_EXTENSIONS 0x3055u
#define U4_EGL_SURFACE_TYPE 0x3033u
#define U4_EGL_RENDERABLE_TYPE 0x3040u
#define U4_EGL_WINDOW_BIT 0x0004u
#define U4_EGL_PBUFFER_BIT 0x0001u
#define U4_EGL_OPENGL_ES2_BIT 0x0004u
#define U4_EGL_CONTEXT_CLIENT_VERSION 0x3098u
#define U4_EGL_PLATFORM_GBM_KHR 0x31D6u
#define U4_EGL_PLATFORM_SURFACELESS_MESA 0x31DDu
#define U4_EGL_LINUX_DMA_BUF_EXT 0x3270u
#define U4_EGL_LINUX_DRM_FOURCC_EXT 0x3271u
#define U4_EGL_DMA_BUF_PLANE0_FD_EXT 0x3272u
#define U4_EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273u
#define U4_EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274u
#define U4_EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443u
#define U4_EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444u
#define U4_EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144u
#define U4_EGL_DONT_CARE (-1)

/* GLES2 bits older gl2.h copies miss */
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT 0x8D00
#endif
#ifndef GL_STENCIL_ATTACHMENT
#define GL_STENCIL_ATTACHMENT 0x8D21
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#define U4_GL_DEPTH24_STENCIL8 0x88F0u
#define U4_GL_DEPTH_COMPONENT16 0x81A5u

/* ================== runtime symbol resolution ================== */

static struct {
  int loaded;
  void *h_gbm, *h_drm, *h_egl;

  struct u4_gbm_device *(*gbm_create_device)(int fd);
  void (*gbm_device_destroy)(struct u4_gbm_device *);
  struct u4_gbm_surface *(*gbm_surface_create)(struct u4_gbm_device *, uint32_t,
                                               uint32_t, uint32_t, uint32_t);
  void (*gbm_surface_destroy)(struct u4_gbm_surface *);
  struct u4_gbm_bo *(*gbm_surface_lock_front_buffer)(struct u4_gbm_surface *);
  void (*gbm_surface_release_buffer)(struct u4_gbm_surface *, struct u4_gbm_bo *);
  struct u4_gbm_bo *(*gbm_bo_create)(struct u4_gbm_device *, uint32_t, uint32_t,
                                     uint32_t, uint32_t);
  void (*gbm_bo_destroy)(struct u4_gbm_bo *);
  uint32_t (*gbm_bo_get_width)(struct u4_gbm_bo *);
  uint32_t (*gbm_bo_get_height)(struct u4_gbm_bo *);
  uint32_t (*gbm_bo_get_stride)(struct u4_gbm_bo *);
  uint32_t (*gbm_bo_get_format)(struct u4_gbm_bo *);
  uint64_t (*gbm_bo_get_modifier)(struct u4_gbm_bo *); /* optional */
  int (*gbm_bo_get_fd)(struct u4_gbm_bo *);
  union u4_gbm_bo_handle (*gbm_bo_get_handle)(struct u4_gbm_bo *);
  void (*gbm_bo_set_user_data)(struct u4_gbm_bo *, void *,
                               void (*)(struct u4_gbm_bo *, void *));
  void *(*gbm_bo_get_user_data)(struct u4_gbm_bo *);

  u4_drmModeRes *(*drmModeGetResources)(int);
  void (*drmModeFreeResources)(u4_drmModeRes *);
  u4_drmModeConnector *(*drmModeGetConnector)(int, uint32_t);
  void (*drmModeFreeConnector)(u4_drmModeConnector *);
  u4_drmModeEncoder *(*drmModeGetEncoder)(int, uint32_t);
  void (*drmModeFreeEncoder)(u4_drmModeEncoder *);
  u4_drmModeCrtc *(*drmModeGetCrtc)(int, uint32_t);
  void (*drmModeFreeCrtc)(u4_drmModeCrtc *);
  int (*drmModeSetCrtc)(int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *,
                        int, u4_drmModeModeInfo *);
  int (*drmModeAddFB2)(int, uint32_t, uint32_t, uint32_t, const uint32_t *,
                       const uint32_t *, const uint32_t *, uint32_t *, uint32_t);
  int (*drmModeAddFB2WithModifiers)(int, uint32_t, uint32_t, uint32_t,
                                    const uint32_t *, const uint32_t *,
                                    const uint32_t *, const uint64_t *, uint32_t *,
                                    uint32_t); /* optional */
  void (*drmModeRmFB)(int, uint32_t);
  int (*drmModePageFlip)(int, uint32_t, uint32_t, uint32_t, void *);
  int (*drmHandleEvent)(int, u4_drmEventContext *);
  int (*drmSetMaster)(int);
  int (*drmDropMaster)(int);

  void *(*eglGetProcAddress)(const char *);
  void *(*eglGetPlatformDisplay)(uint32_t, void *, const intptr_t *);
  unsigned (*eglInitialize)(void *, int32_t *, int32_t *);
  unsigned (*eglTerminate)(void *);
  unsigned (*eglChooseConfig)(void *, const int32_t *, void **, int32_t, int32_t *);
  unsigned (*eglBindAPI)(uint32_t);
  void *(*eglCreateContext)(void *, void *, void *, const int32_t *);
  unsigned (*eglDestroyContext)(void *, void *);
  unsigned (*eglMakeCurrent)(void *, void *, void *, void *);
  void *(*eglGetCurrentContext)(void);
  void *(*eglCreateWindowSurface)(void *, void *, void *, const int32_t *);
  void *(*eglCreatePbufferSurface)(void *, void *, const int32_t *);
  unsigned (*eglDestroySurface)(void *, void *);
  unsigned (*eglSwapBuffers)(void *, void *);
  unsigned (*eglSwapInterval)(void *, int32_t);
  int32_t (*eglGetError)(void);
  const char *(*eglQueryString)(void *, int32_t);
  void *(*eglCreateImageKHR)(void *, void *, uint32_t, void *, const int32_t *);
  unsigned (*eglDestroyImageKHR)(void *, void *);
  void *(*eglCreateSyncKHR)(void *, uint32_t, const int32_t *);
  unsigned (*eglDestroySyncKHR)(void *, void *);
  int32_t (*eglDupNativeFenceFDANDROID)(void *, void *);
  void (*glEGLImageTargetTexture2DOES)(uint32_t, void *);
} G;

static int rsym(void *h, void **slot, const char *name, int required) {
  if (*slot) return 1;
  *slot = dlsym(h, name);
  if (!*slot && required) {
    fprintf(stderr, "[display] dmabuf: dlsym(%s) failed\n", name);
    return 0;
  }
  return 1;
}

static int u4_gfx_libs_load(void) {
  if (G.loaded) return 1;
  G.h_gbm = dlopen("libgbm.so.1", RTLD_NOW | RTLD_GLOBAL);
  G.h_drm = dlopen("libdrm.so.2", RTLD_NOW | RTLD_GLOBAL);
  G.h_egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
  if (!G.h_gbm || !G.h_drm || !G.h_egl) {
    fprintf(stderr, "[display] dmabuf: dlopen failed (gbm=%p drm=%p egl=%p): %s\n",
            G.h_gbm, G.h_drm, G.h_egl, dlerror());
    return 0;
  }
  /* gbm */
  if (!rsym(G.h_gbm, (void **)&G.gbm_create_device, "gbm_create_device", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_device_destroy, "gbm_device_destroy", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_surface_create, "gbm_surface_create", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_surface_destroy, "gbm_surface_destroy", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_surface_lock_front_buffer,
            "gbm_surface_lock_front_buffer", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_surface_release_buffer,
            "gbm_surface_release_buffer", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_create, "gbm_bo_create", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_destroy, "gbm_bo_destroy", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_get_width, "gbm_bo_get_width", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_get_height, "gbm_bo_get_height", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_get_stride, "gbm_bo_get_stride", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_get_format, "gbm_bo_get_format", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_get_fd, "gbm_bo_get_fd", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_get_handle, "gbm_bo_get_handle", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_set_user_data, "gbm_bo_set_user_data", 1) ||
      !rsym(G.h_gbm, (void **)&G.gbm_bo_get_user_data, "gbm_bo_get_user_data", 1))
    return 0;
  rsym(G.h_gbm, (void **)&G.gbm_bo_get_modifier, "gbm_bo_get_modifier", 0);
  /* drm */
  if (!rsym(G.h_drm, (void **)&G.drmModeGetResources, "drmModeGetResources", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeFreeResources, "drmModeFreeResources", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeGetConnector, "drmModeGetConnector", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeFreeConnector, "drmModeFreeConnector", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeGetEncoder, "drmModeGetEncoder", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeFreeEncoder, "drmModeFreeEncoder", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeGetCrtc, "drmModeGetCrtc", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeFreeCrtc, "drmModeFreeCrtc", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeSetCrtc, "drmModeSetCrtc", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeAddFB2, "drmModeAddFB2", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModeRmFB, "drmModeRmFB", 1) ||
      !rsym(G.h_drm, (void **)&G.drmModePageFlip, "drmModePageFlip", 1) ||
      !rsym(G.h_drm, (void **)&G.drmHandleEvent, "drmHandleEvent", 1) ||
      !rsym(G.h_drm, (void **)&G.drmSetMaster, "drmSetMaster", 1) ||
      !rsym(G.h_drm, (void **)&G.drmDropMaster, "drmDropMaster", 1))
    return 0;
  rsym(G.h_drm, (void **)&G.drmModeAddFB2WithModifiers,
       "drmModeAddFB2WithModifiers", 0);
  /* egl (core symbols from the linked libEGL, extensions via GetProcAddress) */
  if (!rsym(G.h_egl, (void **)&G.eglGetProcAddress, "eglGetProcAddress", 1) ||
      !rsym(G.h_egl, (void **)&G.eglInitialize, "eglInitialize", 1) ||
      !rsym(G.h_egl, (void **)&G.eglTerminate, "eglTerminate", 1) ||
      !rsym(G.h_egl, (void **)&G.eglChooseConfig, "eglChooseConfig", 1) ||
      !rsym(G.h_egl, (void **)&G.eglBindAPI, "eglBindAPI", 1) ||
      !rsym(G.h_egl, (void **)&G.eglCreateContext, "eglCreateContext", 1) ||
      !rsym(G.h_egl, (void **)&G.eglDestroyContext, "eglDestroyContext", 1) ||
      !rsym(G.h_egl, (void **)&G.eglMakeCurrent, "eglMakeCurrent", 1) ||
      !rsym(G.h_egl, (void **)&G.eglGetCurrentContext, "eglGetCurrentContext", 1) ||
      !rsym(G.h_egl, (void **)&G.eglCreateWindowSurface, "eglCreateWindowSurface", 1) ||
      !rsym(G.h_egl, (void **)&G.eglCreatePbufferSurface, "eglCreatePbufferSurface", 1) ||
      !rsym(G.h_egl, (void **)&G.eglDestroySurface, "eglDestroySurface", 1) ||
      !rsym(G.h_egl, (void **)&G.eglSwapBuffers, "eglSwapBuffers", 1) ||
      !rsym(G.h_egl, (void **)&G.eglSwapInterval, "eglSwapInterval", 1) ||
      !rsym(G.h_egl, (void **)&G.eglGetError, "eglGetError", 1) ||
      !rsym(G.h_egl, (void **)&G.eglQueryString, "eglQueryString", 1))
    return 0;
  G.eglGetPlatformDisplay =
      (void *(*)(uint32_t, void *, const intptr_t *))dlsym(G.h_egl, "eglGetPlatformDisplay");
  if (!G.eglGetPlatformDisplay)
    G.eglGetPlatformDisplay = (void *(*)(uint32_t, void *, const intptr_t *))
        dlsym(G.h_egl, "eglGetPlatformDisplayEXT");
  if (!G.eglGetPlatformDisplay) {
    fprintf(stderr, "[display] dmabuf: eglGetPlatformDisplay unavailable\n");
    return 0;
  }
  G.eglCreateImageKHR = (void *(*)(void *, void *, uint32_t, void *, const int32_t *))
      G.eglGetProcAddress("eglCreateImageKHR");
  G.eglDestroyImageKHR = (unsigned (*)(void *, void *))
      G.eglGetProcAddress("eglDestroyImageKHR");
  G.eglCreateSyncKHR = (void *(*)(void *, uint32_t, const int32_t *))
      G.eglGetProcAddress("eglCreateSyncKHR");
  G.eglDestroySyncKHR = (unsigned (*)(void *, void *))
      G.eglGetProcAddress("eglDestroySyncKHR");
  G.eglDupNativeFenceFDANDROID = (int32_t (*)(void *, void *))
      G.eglGetProcAddress("eglDupNativeFenceFDANDROID");
  G.glEGLImageTargetTexture2DOES = (void (*)(uint32_t, void *))
      G.eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!G.glEGLImageTargetTexture2DOES)
    G.glEGLImageTargetTexture2DOES = (void (*)(uint32_t, void *))
        dlsym(RTLD_DEFAULT, "glEGLImageTargetTexture2DOES");
  if (!G.eglCreateImageKHR || !G.eglDestroyImageKHR ||
      !G.glEGLImageTargetTexture2DOES) {
    fprintf(stderr, "[display] dmabuf: EGLImage/dmabuf import extensions missing\n");
    return 0;
  }
  G.loaded = 1;
  return 1;
}

/* ================== backend state ================== */

#define U4_IPC_RING 3

struct ipc_slot {
  struct u4_gbm_bo *bo;
  void *img; /* EGLImageKHR */
  unsigned tex, fbo;
  uint32_t w, h, stride, fourcc;
  uint64_t mod;
};

static struct {
  u4_disp_kind_t kind; /* U4_DISP_NONE until an init succeeds */
  int drm_fd;          /* KMS card (kmsdrm) / render node (ipc) */
  int is_master;

  /* kmsdrm */
  u4_drmModeRes *res;
  u4_drmModeConnector *conn;
  uint32_t crtc_id, conn_id;
  u4_drmModeCrtc *saved_crtc;
  u4_drmModeModeInfo mode;
  struct u4_gbm_surface *gsurf;
  struct u4_gbm_bo *prev_bo;
  int flip_pending, crtc_set, first_flip_logged;
  u4_drmEventContext evctx;

  /* egl common */
  struct u4_gbm_device *gbm;
  void *edpy, *ecfg, *esurf; /* esurf = window surf (kmsdrm) / pbuffer or
                              * NULL surfaceless (ipc) */
  int surfaceless, fence_ext;
  void *root_ctx;

  /* ipc */
  int sock, sock_ok;
  struct ipc_slot ring[U4_IPC_RING];
  int cur;
  unsigned seq;
  unsigned depth_rb;
  int depth_mode; /* 0 none, 1 depth16, 2 depth24+stencil8 */
} B;

static const char *disp_cfg(const char *key) {
  const char *v = u4_config_str("display", key, "");
  return (v && *v) ? v : NULL;
}

static const char *disp_env_or_cfg(const char *env, const char *key) {
  const char *v = getenv(env);
  if (v && *v) return v;
  return disp_cfg(key);
}

/* Preferred mode of the first CONNECTED connector from /sys/class/drm —
 * readable without DRM master; gives the panel size for the IPC ring. */
static int sysfs_preferred_mode(int *w, int *h) {
  const char *base = "/sys/class/drm";
  char path[160], mode[64];
  DIR *d = opendir(base);
  if (!d) return 0;
  struct dirent *e;
  while ((e = readdir(d))) {
    if (strncmp(e->d_name, "card", 4) != 0 || !strchr(e->d_name, '-'))
      continue;
    snprintf(path, sizeof path, "%s/%s/status", base, e->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    char stat[16] = {0};
    int connected = fgets(stat, sizeof stat, f) &&
                    strncmp(stat, "connected", 9) == 0;
    fclose(f);
    if (!connected) continue;
    snprintf(path, sizeof path, "%s/%s/modes", base, e->d_name);
    FILE *m = fopen(path, "r");
    if (!m) continue;
    if (fgets(mode, sizeof mode, m)) {
      int pw, ph;
      if (sscanf(mode, "%dx%d", &pw, &ph) == 2 && pw > 0 && ph > 0) {
        *w = pw;
        *h = ph;
      }
    }
    fclose(m);
    break;
  }
  closedir(d);
  return *w != 0;
}

/* ================== KMSDRM: direct plane scanout ================== */

static void u4_flip_noop(int fd, unsigned seq, unsigned sec, unsigned usec,
                         void *data) {
  (void)fd; (void)seq; (void)sec; (void)usec; (void)data;
}

static void kmsdrm_fb_destroy_cb(struct u4_gbm_bo *bo, void *data) {
  (void)bo;
  uint32_t *fb = data;
  if (fb && *fb && B.drm_fd >= 0)
    G.drmModeRmFB(B.drm_fd, *fb);
  free(fb);
}

static uint32_t kmsdrm_addfb(struct u4_gbm_bo *bo) {
  uint32_t handles[4] = {G.gbm_bo_get_handle(bo).u32, 0, 0, 0};
  uint32_t pitches[4] = {G.gbm_bo_get_stride(bo), 0, 0, 0};
  uint32_t offsets[4] = {0, 0, 0, 0};
  uint32_t fb = 0;
  if (G.drmModeAddFB2(B.drm_fd, G.gbm_bo_get_width(bo), G.gbm_bo_get_height(bo),
                      G.gbm_bo_get_format(bo), handles, pitches, offsets, &fb,
                      0) != 0)
    return 0;
  return fb;
}

/* AddFB2 for a scanout BO, cached in the BO's user_data (one FB per BO;
 * the destroy callback RmFBs it when gbm frees the BO). */
static uint32_t kmsdrm_fb_for(struct u4_gbm_bo *bo) {
  uint32_t *cached = G.gbm_bo_get_user_data(bo);
  if (cached)
    return *cached;

  uint32_t fb = 0;
  uint64_t mod = G.gbm_bo_get_modifier ? G.gbm_bo_get_modifier(bo)
                                       : U4_DRM_FORMAT_MOD_INVALID;
  if (G.drmModeAddFB2WithModifiers && G.gbm_bo_get_modifier &&
      mod != U4_DRM_FORMAT_MOD_INVALID) {
    uint32_t handles[4] = {G.gbm_bo_get_handle(bo).u32, 0, 0, 0};
    uint32_t pitches[4] = {G.gbm_bo_get_stride(bo), 0, 0, 0};
    uint32_t offsets[4] = {0, 0, 0, 0};
    uint64_t mods[4] = {mod, 0, 0, 0};
    G.drmModeAddFB2WithModifiers(B.drm_fd, G.gbm_bo_get_width(bo),
                                 G.gbm_bo_get_height(bo), G.gbm_bo_get_format(bo),
                                 handles, pitches, offsets, mods, &fb,
                                 U4_DRM_MODE_FB_MODIFIERS);
  }
  if (!fb)
    fb = kmsdrm_addfb(bo);
  if (!fb)
    return 0;

  uint32_t *slot = malloc(sizeof *slot);
  if (!slot) return 0;
  *slot = fb;
  G.gbm_bo_set_user_data(bo, slot, kmsdrm_fb_destroy_cb);
  return fb;
}

static void kmsdrm_wait_flip(int timeout_ms) {
  if (!B.flip_pending) return;
  fd_set rfds;
  struct timeval tv = {.tv_sec = 0, .tv_usec = timeout_ms * 1000};
  FD_ZERO(&rfds);
  FD_SET(B.drm_fd, &rfds);
  if (select(B.drm_fd + 1, &rfds, NULL, NULL, &tv) > 0)
    G.drmHandleEvent(B.drm_fd, &B.evctx);
  B.flip_pending = 0; /* event consumed or timed out */
}

static void kmsdrm_present(void) {
  kmsdrm_wait_flip(100); /* the previous flip must retire before reuse */
  if (!G.eglSwapBuffers(B.edpy, B.esurf)) {
    static int n;
    if (n++ < 10) fprintf(stderr, "[display] kmsdrm: eglSwapBuffers failed\n");
    return;
  }
  struct u4_gbm_bo *bo = G.gbm_surface_lock_front_buffer(B.gsurf);
  if (!bo) return;
  uint32_t fb = kmsdrm_fb_for(bo);
  if (fb) {
    if (!B.crtc_set) {
      if (G.drmModeSetCrtc(B.drm_fd, B.crtc_id, fb, 0, 0, &B.conn_id, 1,
                           &B.mode) == 0) {
        B.crtc_set = 1;
        fprintf(stderr, "[display] kmsdrm: scanout live %ux%u on crtc %u\n",
                B.mode.hdisplay, B.mode.vdisplay, B.crtc_id);
      } else {
        static int n;
        if (n++ < 10)
          fprintf(stderr, "[display] kmsdrm: SetCrtc failed: %s\n", strerror(errno));
      }
    } else {
      if (G.drmModePageFlip(B.drm_fd, B.crtc_id, fb,
                            U4_DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0) {
        B.flip_pending = 1;
        if (!B.first_flip_logged) {
          B.first_flip_logged = 1;
          fprintf(stderr, "[display] kmsdrm: page flips running\n");
        }
      } else {
        kmsdrm_wait_flip(200); /* EBUSY: drain the queue, retry once */
        if (G.drmModePageFlip(B.drm_fd, B.crtc_id, fb,
                              U4_DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0)
          B.flip_pending = 1;
      }
    }
  }
  if (B.prev_bo)
    G.gbm_surface_release_buffer(B.gsurf, B.prev_bo);
  B.prev_bo = bo;
}

static void kmsdrm_restore(void) {
  if (B.crtc_set && B.saved_crtc) {
    G.drmModeSetCrtc(B.drm_fd, B.saved_crtc->crtc_id, B.saved_crtc->buffer_id,
                     B.saved_crtc->x, B.saved_crtc->y, &B.conn_id, 1,
                     B.saved_crtc->mode_valid ? &B.saved_crtc->mode : NULL);
    fprintf(stderr, "[display] kmsdrm: CRTC restored\n");
  }
  B.crtc_set = 0;
}

/* ================== DMABUF IPC ring ================== */

static int ipc_connect_socket(const char *path) {
  static const int types[3] = {SOCK_SEQPACKET, SOCK_DGRAM, SOCK_STREAM};
  for (int i = 0; i < 3; i++) {
    int fd = socket(AF_UNIX, types[i], 0);
    if (fd < 0) continue;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof addr.sun_path - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      return fd;
    close(fd);
  }
  return -1;
}

static int ipc_send_fds(int sock, const u4_dmabuf_frame_msg_t *msg,
                        const int *fds, int nfd) {
  struct iovec iov = {(void *)msg, sizeof *msg};
  struct msghdr mh;
  memset(&mh, 0, sizeof mh);
  mh.msg_iov = &iov;
  mh.msg_iovlen = 1;
  char cbuf[CMSG_SPACE(2 * sizeof(int))];
  memset(cbuf, 0, sizeof cbuf);
  mh.msg_control = cbuf;
  mh.msg_controllen = CMSG_SPACE(nfd * sizeof(int));
  struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(nfd * sizeof(int));
  memcpy(CMSG_DATA(cm), fds, nfd * sizeof(int));
  return sendmsg(sock, &mh, MSG_NOSIGNAL) == (ssize_t)sizeof *msg ? 0 : -1;
}

static int ipc_send_frame(struct ipc_slot *s, unsigned seq) {
  if (!B.sock_ok) return -1;
  int dma = G.gbm_bo_get_fd(s->bo);
  if (dma < 0) return -1;
  int fence = -1;
  if (B.fence_ext && G.eglCreateSyncKHR && G.eglDupNativeFenceFDANDROID) {
    void *sync = G.eglCreateSyncKHR(B.edpy, U4_EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    if (sync) {
      /* EGL_ANDROID_native_fence_sync order: a sync born without an fd gets
       * its fence inserted at the NEXT flush — glFlush() here is what makes
       * it bracket every draw submitted so far; only then may the fd be
       * dup'ed out. */
      glFlush();
      fence = G.eglDupNativeFenceFDANDROID(B.edpy, sync);
      G.eglDestroySyncKHR(B.edpy, sync);
    }
  }
  if (fence < 0)
    glFinish(); /* fence unavailable: drain the GPU before the host reads */
  u4_dmabuf_frame_msg_t msg;
  memset(&msg, 0, sizeof msg);
  memcpy(msg.magic, "U4DB", 4);
  msg.version = U4_DMABUF_PROTO_VERSION;
  msg.width = s->w;
  msg.height = s->h;
  msg.fourcc = s->fourcc;
  msg.stride = s->stride;
  msg.offset = 0;
  msg.modifier_lo = (unsigned)(s->mod & 0xffffffffu);
  msg.modifier_hi = (unsigned)(s->mod >> 32);
  msg.frame_seq = seq;
  int fds[2] = {dma, fence};
  int nfd = 1;
  if (fence >= 0) {
    msg.flags |= U4_DMABUF_FLAG_FENCE_FD;
    nfd = 2;
  }
  int rc = ipc_send_fds(B.sock, &msg, fds, nfd);
  close(dma);
  if (fence >= 0) close(fence);
  if (rc != 0) {
    static int n;
    B.sock_ok = 0;
    if (n++ < 5)
      fprintf(stderr,
              "[display] dmabuf-ipc: sendmsg failed (host gone?) — stopping sends\n");
  }
  return rc;
}

static void ipc_present(void) {
  struct ipc_slot *s = &B.ring[B.cur];
  ipc_send_frame(s, B.seq++); /* flush/fence happens inside, before sendmsg */
  B.cur = (B.cur + 1) % U4_IPC_RING;
  /* Aim rendering at the fresh slot right away: a scene/renderer that
   * starts drawing without rebinding framebuffer 0 first would otherwise
   * keep landing in the BO just handed to the host. */
  glBindFramebuffer(GL_FRAMEBUFFER, B.ring[B.cur].fbo);
}

/* Import one GBM BO as EGLImage + GLES2 texture + color FBO. Cleans up
 * its partial state on failure (the caller still owns/destroys the BO). */
static int ipc_slot_setup(struct ipc_slot *s, struct u4_gbm_bo *bo) {
  memset(s, 0, sizeof *s);
  s->bo = bo;
  s->w = G.gbm_bo_get_width(bo);
  s->h = G.gbm_bo_get_height(bo);
  s->stride = G.gbm_bo_get_stride(bo);
  s->fourcc = G.gbm_bo_get_format(bo);
  s->mod = G.gbm_bo_get_modifier ? G.gbm_bo_get_modifier(bo)
                                 : U4_DRM_FORMAT_MOD_INVALID;

  int fd = G.gbm_bo_get_fd(bo);
  if (fd < 0) {
    fprintf(stderr, "[display] dmabuf-ipc: gbm_bo_get_fd failed\n");
    return -1;
  }
  void *img = NULL;
  /* first try WITH the explicit modifier (when the driver reports one),
   * then without (treated as linear by the importer). Mesa requires the
   * full attrib set: WIDTH, HEIGHT, FOURCC, FD, OFFSET, PITCH — an
   * incomplete list is rejected with EGL_BAD_PARAMETER. */
  for (int pass_mod = 0; pass_mod < 2 && !img; pass_mod++) {
    int32_t attribs[19];
    int n = 0;
    attribs[n++] = U4_EGL_WIDTH;
    attribs[n++] = (int32_t)s->w;
    attribs[n++] = U4_EGL_HEIGHT;
    attribs[n++] = (int32_t)s->h;
    attribs[n++] = U4_EGL_LINUX_DRM_FOURCC_EXT;
    attribs[n++] = (int32_t)s->fourcc;
    attribs[n++] = U4_EGL_DMA_BUF_PLANE0_FD_EXT;
    attribs[n++] = fd;
    attribs[n++] = U4_EGL_DMA_BUF_PLANE0_OFFSET_EXT;
    attribs[n++] = 0;
    attribs[n++] = U4_EGL_DMA_BUF_PLANE0_PITCH_EXT;
    attribs[n++] = (int32_t)s->stride;
    int use_mod = pass_mod == 0 && s->mod != U4_DRM_FORMAT_MOD_INVALID &&
                  G.gbm_bo_get_modifier;
    if (use_mod) {
      attribs[n++] = U4_EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
      attribs[n++] = (int32_t)(s->mod & 0xffffffffu);
      attribs[n++] = U4_EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
      attribs[n++] = (int32_t)(s->mod >> 32);
    }
    attribs[n++] = U4_EGL_NONE;
    img = G.eglCreateImageKHR(B.edpy, NULL /* EGL_NO_CONTEXT */,
                              U4_EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
    if (!img)
      fprintf(stderr,
              "[display] dmabuf-ipc: eglCreateImageKHR(dmabuf %ux%u %.4s "
              "stride=%u mod=%s pass=%d) failed eglerror=0x%x\n",
              s->w, s->h, (const char *)&s->fourcc, s->stride,
              s->mod == U4_DRM_FORMAT_MOD_INVALID
                  ? "INVALID"
                  : (s->mod == 0 ? "LINEAR" : "tiled"),
              pass_mod, (unsigned)(G.eglGetError ? G.eglGetError() : 0));
  }
  close(fd);
  if (!img)
    return -1;
  s->img = img;
  glGenTextures(1, &s->tex);
  glBindTexture(GL_TEXTURE_2D, s->tex);
  G.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, s->img);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glGenFramebuffers(1, &s->fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         s->tex, 0);
  return 0;
}

/* Allocate + import one ring slot, walking (format x flags) combos until
 * one imports cleanly (Panfrost may hand out AFBC-modifier BOs that some
 * importers reject — linear is the portable fallback). */
static void ipc_slot_teardown(struct ipc_slot *s);
static int ipc_slot_alloc(struct ipc_slot *s, int w, int h) {
  static const uint32_t fmts[2] = {U4_DRM_FORMAT_XRGB8888,
                                   U4_DRM_FORMAT_ARGB8888};
  static const uint32_t flagsets[2] = {
      U4_GBM_BO_USE_RENDERING | U4_GBM_BO_USE_LINEAR, U4_GBM_BO_USE_RENDERING};
  for (int f = 0; f < 2; f++) {
    for (int g = 0; g < 2; g++) {
      struct u4_gbm_bo *bo = G.gbm_bo_create(B.gbm, w, h, fmts[f], flagsets[g]);
      if (!bo) {
        fprintf(stderr, "[display] dmabuf-ipc: bo_create %.4s flags=0x%x failed\n",
                (const char *)&fmts[f], flagsets[g]);
        continue;
      }
      if (ipc_slot_setup(s, bo) == 0)
        return 0;
      ipc_slot_teardown(s); /* also destroys the bo */
    }
  }
  return -1;
}

static void ipc_slot_teardown(struct ipc_slot *s) {
  if (s->fbo) glDeleteFramebuffers(1, &s->fbo);
  if (s->tex) glDeleteTextures(1, &s->tex);
  if (s->img) G.eglDestroyImageKHR(B.edpy, s->img);
  if (s->bo) G.gbm_bo_destroy(s->bo);
  memset(s, 0, sizeof *s);
}

static void ipc_teardown(void) {
  if (B.root_ctx) {
    /* GL deletes need a current context; the ring objects share root */
    G.eglMakeCurrent(B.edpy, B.surfaceless ? NULL : B.esurf,
                     B.surfaceless ? NULL : B.esurf, B.root_ctx);
    for (int i = 0; i < U4_IPC_RING; i++)
      ipc_slot_teardown(&B.ring[i]);
    if (B.depth_rb) glDeleteRenderbuffers(1, &B.depth_rb);
    B.depth_rb = 0;
    B.depth_mode = 0;
    G.eglMakeCurrent(B.edpy, NULL, NULL, NULL);
    G.eglDestroyContext(B.edpy, B.root_ctx);
    B.root_ctx = NULL;
  }
  if (B.sock >= 0) close(B.sock);
  B.sock = -1;
  B.sock_ok = 0;
}

/* ================== EGL common ================== */

static int egl_open_display(int surfaceless_ok) {
  B.edpy = G.eglGetPlatformDisplay(U4_EGL_PLATFORM_GBM_KHR, B.gbm, NULL);
  if (B.edpy) {
    int32_t maj, min;
    if (G.eglInitialize(B.edpy, &maj, &min))
      return 1;
    B.edpy = NULL;
  }
  if (surfaceless_ok) {
    B.edpy = G.eglGetPlatformDisplay(U4_EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    if (B.edpy) {
      int32_t maj, min;
      if (G.eglInitialize(B.edpy, &maj, &min))
        return 1;
      B.edpy = NULL;
    }
  }
  fprintf(stderr, "[display] dmabuf: eglInitialize failed\n");
  return 0;
}

static void egl_probe_fence(void) {
  const char *ext = G.eglQueryString(B.edpy, U4_EGL_EXTENSIONS);
  B.fence_ext = ext && strstr(ext, "EGL_ANDROID_native_fence_sync") &&
                G.eglCreateSyncKHR && G.eglDupNativeFenceFDANDROID;
  if (ext) { /* one-line import capability note for dmabuf hosts */
    fprintf(stderr, "[display] egl: dma_buf import=%d modifiers=%d native_fence=%d\n",
            strstr(ext, "EGL_EXT_image_dma_buf_import") != NULL,
            strstr(ext, "EGL_EXT_image_dma_buf_import_modifiers") != NULL,
            B.fence_ext);
  }
}

static void *egl_create_es2_context(void *share) {
  int32_t attribs[] = {U4_EGL_CONTEXT_CLIENT_VERSION, 2, U4_EGL_NONE};
  return G.eglCreateContext(B.edpy, B.ecfg, share, attribs);
}

static int egl_choose_cfg(int surface_type, int alpha_hint) {
  int32_t attribs[17];
  int n = 0;
  attribs[n++] = U4_EGL_RENDERABLE_TYPE;
  attribs[n++] = U4_EGL_OPENGL_ES2_BIT;
  attribs[n++] = U4_EGL_SURFACE_TYPE;
  attribs[n++] = surface_type;
  attribs[n++] = U4_EGL_RED_SIZE;
  attribs[n++] = 8;
  attribs[n++] = U4_EGL_GREEN_SIZE;
  attribs[n++] = 8;
  attribs[n++] = U4_EGL_BLUE_SIZE;
  attribs[n++] = 8;
  attribs[n++] = U4_EGL_ALPHA_SIZE;
  attribs[n++] = alpha_hint;
  attribs[n++] = U4_EGL_DEPTH_SIZE;
  attribs[n++] = 24;
  attribs[n++] = U4_EGL_STENCIL_SIZE;
  attribs[n++] = 8;
  attribs[n++] = U4_EGL_NONE;
  void *cfg = NULL;
  int32_t cnt = 0;
  if (!G.eglChooseConfig(B.edpy, attribs, &cfg, 1, &cnt) || cnt < 1)
    return 0;
  B.ecfg = cfg;
  return 1;
}

/* ================== init / shutdown ================== */

static void u4_dmabuf_register_atexit(void) {
  static int done;
  if (!done) {
    done = 1;
    atexit(u4_dmabuf_backend_shutdown);
  }
}

void u4_dmabuf_backend_shutdown(void) {
  if (B.kind == U4_DISP_KMSDRM) {
    kmsdrm_restore();
    if (B.gsurf) {
      G.gbm_surface_destroy(B.gsurf); /* fires the RmFB user_data callbacks */
      B.gsurf = NULL;
      B.prev_bo = NULL;
    }
  } else if (B.kind == U4_DISP_DMABUF_IPC) {
    ipc_teardown();
  }
  if (B.edpy) {
    G.eglMakeCurrent(B.edpy, NULL, NULL, NULL);
    if (B.root_ctx) {
      G.eglDestroyContext(B.edpy, B.root_ctx);
      B.root_ctx = NULL;
    }
    if (B.esurf) {
      G.eglDestroySurface(B.edpy, B.esurf);
      B.esurf = NULL;
    }
    G.eglTerminate(B.edpy);
    B.edpy = NULL;
  }
  if (B.gbm) {
    G.gbm_device_destroy(B.gbm);
    B.gbm = NULL;
  }
  if (B.conn) {
    G.drmModeFreeConnector(B.conn);
    B.conn = NULL;
  }
  if (B.saved_crtc) {
    G.drmModeFreeCrtc(B.saved_crtc);
    B.saved_crtc = NULL;
  }
  if (B.res) {
    G.drmModeFreeResources(B.res);
    B.res = NULL;
  }
  if (B.drm_fd >= 0) {
    if (B.is_master) G.drmDropMaster(B.drm_fd);
    close(B.drm_fd);
    B.drm_fd = -1;
  }
  B.kind = U4_DISP_NONE;
  B.surfaceless = 0;
}

static int kmsdrm_try_card(const char *path) {
  int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0) return -1;
  u4_drmModeRes *res = G.drmModeGetResources(fd);
  if (!res) {
    close(fd);
    return -1;
  }
  u4_drmModeConnector *conn = NULL;
  for (int i = 0; i < res->count_connectors && !conn; i++) {
    u4_drmModeConnector *c = G.drmModeGetConnector(fd, res->connectors[i]);
    if (!c) continue;
    if (c->connection == U4_DRM_MODE_CONNECTED && c->count_modes > 0)
      conn = c;
    else
      G.drmModeFreeConnector(c);
  }
  if (!conn) {
    G.drmModeFreeResources(res);
    close(fd);
    return -1;
  }
  B.drm_fd = fd;
  B.res = res;
  B.conn = conn;
  return 0;
}

static int kmsdrm_init(int w_hint, int h_hint, int *out_w, int *out_h) {
  const char *dev = disp_env_or_cfg("U4_DRM_DEVICE", "drm_device");
  char path[64];
  int rc = -1;
  if (dev) {
    rc = kmsdrm_try_card(dev);
    if (rc != 0)
      fprintf(stderr, "[display] kmsdrm: no KMS display on %s\n", dev);
  } else {
    for (int card = 0; card < 4 && rc != 0; card++) {
      snprintf(path, sizeof path, "/dev/dri/card%d", card);
      rc = kmsdrm_try_card(path);
    }
    if (rc != 0)
      fprintf(stderr, "[display] kmsdrm: no /dev/dri/card0..3 with a connected display\n");
  }
  if (rc != 0)
    goto fail;

  /* master check FIRST — before any GBM/EGL object exists, so a Sway/Xorg
   * holding DRM master makes this backend fail with zero side effects */
  if (G.drmSetMaster(B.drm_fd) != 0) {
    fprintf(stderr,
            "[display] kmsdrm: drmSetMaster(fd=%d) failed: %s — another master "
            "(compositor) owns the display, falling back\n",
            B.drm_fd, strerror(errno));
    goto fail;
  }
  B.is_master = 1;

  /* preferred mode (fallback: first) */
  u4_drmModeModeInfo *mode = &B.conn->modes[0];
  for (int i = 0; i < B.conn->count_modes; i++)
    if (B.conn->modes[i].type & U4_DRM_MODE_TYPE_PREFERRED) {
      mode = &B.conn->modes[i];
      break;
    }
  B.mode = *mode;
  B.conn_id = B.conn->connector_id;
  if (w_hint > 0 && h_hint > 0 &&
      ((unsigned)w_hint != B.mode.hdisplay || (unsigned)h_hint != B.mode.vdisplay))
    fprintf(stderr,
            "[display] kmsdrm: hint %dx%d ignored — panel mode %ux%u (%s@%u) rules\n",
            w_hint, h_hint, B.mode.hdisplay, B.mode.vdisplay, B.mode.name,
            B.mode.vrefresh);

  /* CRTC: reuse the connector's bound encoder, else search a matching one */
  B.crtc_id = 0;
  if (B.conn->encoder_id) {
    u4_drmModeEncoder *enc = G.drmModeGetEncoder(B.drm_fd, B.conn->encoder_id);
    if (enc) {
      for (int i = 0; i < B.res->count_crtcs; i++)
        if (B.res->crtcs[i] == enc->crtc_id) {
          B.crtc_id = enc->crtc_id;
          break;
        }
      G.drmModeFreeEncoder(enc);
    }
  }
  if (!B.crtc_id) {
    for (int e = 0; e < B.conn->count_encoders && !B.crtc_id; e++) {
      u4_drmModeEncoder *enc = G.drmModeGetEncoder(B.drm_fd, B.conn->encoders[e]);
      if (!enc) continue;
      for (int i = 0; i < B.res->count_crtcs; i++)
        if (enc->possible_crtcs & (1u << i)) {
          B.crtc_id = B.res->crtcs[i];
          break;
        }
      G.drmModeFreeEncoder(enc);
    }
  }
  if (!B.crtc_id) {
    fprintf(stderr, "[display] kmsdrm: no usable CRTC for connector %u\n", B.conn_id);
    goto fail;
  }
  B.saved_crtc = G.drmModeGetCrtc(B.drm_fd, B.crtc_id);

  /* GBM + EGL on the KMS card (SDL's kmsdrm backend does the same; kmsro
   * links the display driver with the GPU driver, so scanout-capable BOs
   * come out allocated through the right device) */
  B.gbm = G.gbm_create_device(B.drm_fd);
  if (!B.gbm) {
    fprintf(stderr, "[display] kmsdrm: gbm_create_device failed\n");
    goto fail;
  }
  static const uint32_t fmts[2] = {U4_DRM_FORMAT_XRGB8888, U4_DRM_FORMAT_ARGB8888};
  uint32_t fmt = 0;
  for (int i = 0; i < 2 && !B.gsurf; i++) {
    B.gsurf = G.gbm_surface_create(B.gbm, B.mode.hdisplay, B.mode.vdisplay, fmts[i],
                                   U4_GBM_BO_USE_SCANOUT | U4_GBM_BO_USE_RENDERING);
    if (B.gsurf) fmt = fmts[i];
  }
  if (!B.gsurf) {
    fprintf(stderr, "[display] kmsdrm: gbm_surface_create failed\n");
    goto fail;
  }

  /* scanout validation: a standalone BO must round-trip AddFB2, else the
   * plane cannot scan this format out and every present would fail late */
  {
    struct u4_gbm_bo *bo = NULL;
    for (int i = 0; i < 2 && !bo; i++)
      bo = G.gbm_bo_create(B.gbm, B.mode.hdisplay, B.mode.vdisplay, fmts[i],
                           U4_GBM_BO_USE_SCANOUT | U4_GBM_BO_USE_RENDERING);
    if (!bo) {
      fprintf(stderr, "[display] kmsdrm: scanout gbm_bo_create failed\n");
      goto fail;
    }
    uint32_t fb = kmsdrm_addfb(bo);
    if (!fb) {
      fprintf(stderr, "[display] kmsdrm: AddFB2 scanout validation failed: %s\n",
              strerror(errno));
      G.gbm_bo_destroy(bo);
      goto fail;
    }
    G.drmModeRmFB(B.drm_fd, fb);
    G.gbm_bo_destroy(bo);
  }

  if (!egl_open_display(0))
    goto fail;
  G.eglBindAPI(U4_EGL_OPENGL_ES_API);
  if (!egl_choose_cfg(U4_EGL_WINDOW_BIT, fmt == U4_DRM_FORMAT_ARGB8888 ? 8 : 0) &&
      !egl_choose_cfg(U4_EGL_WINDOW_BIT, U4_EGL_DONT_CARE)) {
    fprintf(stderr, "[display] kmsdrm: eglChooseConfig(window) failed\n");
    goto fail;
  }
  B.esurf = G.eglCreateWindowSurface(B.edpy, B.ecfg, B.gsurf, NULL);
  if (!B.esurf) {
    fprintf(stderr, "[display] kmsdrm: eglCreateWindowSurface(gbm) failed\n");
    goto fail;
  }
  egl_probe_fence();

  B.kind = U4_DISP_KMSDRM;
  memset(&B.evctx, 0, sizeof B.evctx);
  B.evctx.version = 2;
  B.evctx.page_flip_handler = u4_flip_noop;
  u4_dmabuf_register_atexit();
  *out_w = B.mode.hdisplay;
  *out_h = B.mode.vdisplay;
  fprintf(stderr,
          "[display] kmsdrm: ready fd=%d conn=%u crtc=%u %ux%u@%u fmt=%.4s "
          "(master ok, fence_ext=%d)\n",
          B.drm_fd, B.conn_id, B.crtc_id, B.mode.hdisplay, B.mode.vdisplay,
          B.mode.vrefresh, (const char *)&fmt, B.fence_ext);
  return 0;
fail:
  u4_dmabuf_backend_shutdown();
  return -1;
}

static int ipc_init(int w_hint, int h_hint, int *out_w, int *out_h) {
  const char *sock_path = disp_env_or_cfg("U4_DMABUF_SOCKET", "dmabuf_socket");
  if (!sock_path) {
    fprintf(stderr, "[display] dmabuf-ipc: no socket configured\n");
    return -1;
  }
  B.sock = ipc_connect_socket(sock_path);
  if (B.sock < 0) {
    fprintf(stderr, "[display] dmabuf-ipc: connect(%s) failed: %s\n", sock_path,
            strerror(errno));
    return -1;
  }
  B.sock_ok = 1;

  const char *dev = disp_env_or_cfg("U4_DRM_DEVICE", "drm_device");
  const char *render = dev ? dev : "/dev/dri/renderD128";
  B.drm_fd = open(render, O_RDWR | O_CLOEXEC);
  if (B.drm_fd < 0) {
    fprintf(stderr, "[display] dmabuf-ipc: open(%s) failed: %s\n", render,
            strerror(errno));
    goto fail;
  }
  B.gbm = G.gbm_create_device(B.drm_fd);
  if (!B.gbm) {
    fprintf(stderr, "[display] dmabuf-ipc: gbm_create_device(%s) failed\n", render);
    goto fail;
  }
  if (!egl_open_display(1))
    goto fail;
  G.eglBindAPI(U4_EGL_OPENGL_ES_API);
  if (!egl_choose_cfg(U4_EGL_PBUFFER_BIT, 0) &&
      !egl_choose_cfg(U4_EGL_PBUFFER_BIT, U4_EGL_DONT_CARE)) {
    fprintf(stderr, "[display] dmabuf-ipc: eglChooseConfig(pbuffer) failed\n");
    goto fail;
  }
  egl_probe_fence();

  /* persistent share root; doubles as the surfaceless-capability probe */
  B.root_ctx = egl_create_es2_context(NULL);
  if (!B.root_ctx) {
    fprintf(stderr, "[display] dmabuf-ipc: root eglCreateContext failed\n");
    goto fail;
  }
  if (G.eglMakeCurrent(B.edpy, NULL, NULL, B.root_ctx)) {
    B.surfaceless = 1;
  } else {
    int32_t attribs[] = {U4_EGL_WIDTH, 1, U4_EGL_HEIGHT, 1, U4_EGL_NONE};
    B.esurf = G.eglCreatePbufferSurface(B.edpy, B.ecfg, attribs);
    if (!B.esurf || !G.eglMakeCurrent(B.edpy, B.esurf, B.esurf, B.root_ctx)) {
      fprintf(stderr, "[display] dmabuf-ipc: no surfaceless context nor pbuffer\n");
      goto fail;
    }
  }

  /* ring size: explicit U4_RES wins, else the panel's preferred mode from
   * sysfs, else 640x480 (w/h hint from egl_shim is only U4_RES-derived
   * anyway — same source, no second opinion to honor) */
  int w = 0, h = 0;
  const char *res = getenv("U4_RES");
  if (res && !(sscanf(res, "%dx%d", &w, &h) == 2 && w > 0 && h > 0)) {
    w = 0;
    h = 0;
  }
  if (w <= 0 || h <= 0)
    sysfs_preferred_mode(&w, &h);
  if (w <= 0 || h <= 0) {
    w = 640;
    h = 480;
  }
  (void)w_hint;
  (void)h_hint;

  uint32_t used_fmt = 0;
  for (int i = 0; i < U4_IPC_RING; i++) {
    if (ipc_slot_alloc(&B.ring[i], w, h) != 0) {
      fprintf(stderr, "[display] dmabuf-ipc: ring slot %d allocation failed\n", i);
      goto fail;
    }
    used_fmt = B.ring[i].fourcc;
  }

  /* one shared depth(+stencil) renderbuffer attached to every ring FBO —
   * the engine's window framebuffer must carry depth for 3D */
  glGenRenderbuffers(1, &B.depth_rb);
  glBindRenderbuffer(GL_RENDERBUFFER, B.depth_rb);
  glRenderbufferStorage(GL_RENDERBUFFER, U4_GL_DEPTH24_STENCIL8, w, h);
  if (glGetError() != GL_NO_ERROR) {
    glRenderbufferStorage(GL_RENDERBUFFER, U4_GL_DEPTH_COMPONENT16, w, h);
    B.depth_mode = 1; /* depth only */
  } else {
    B.depth_mode = 2; /* depth + stencil */
  }
  for (int i = 0; i < U4_IPC_RING; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, B.ring[i].fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                              B.depth_rb);
    if (B.depth_mode == 2)
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                GL_RENDERBUFFER, B.depth_rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "[display] dmabuf-ipc: ring FBO %d incomplete\n", i);
      goto fail;
    }
  }
  glBindFramebuffer(GL_FRAMEBUFFER, B.ring[0].fbo);
  G.eglMakeCurrent(B.edpy, B.surfaceless ? NULL : B.esurf,
                   B.surfaceless ? NULL : B.esurf, NULL);

  B.kind = U4_DISP_DMABUF_IPC;
  B.cur = 0;
  B.seq = 0;
  u4_dmabuf_register_atexit();
  *out_w = B.ring[0].w;
  *out_h = B.ring[0].h;
  fprintf(stderr,
          "[display] dmabuf-ipc: ready sock=%s render=%s %ux%u fmt=%.4s "
          "stride=%u ring=%d%s fence_ext=%d depth=%s\n",
          sock_path, render, B.ring[0].w, B.ring[0].h, (const char *)&used_fmt,
          B.ring[0].stride, U4_IPC_RING, B.surfaceless ? " surfaceless" : "",
          B.fence_ext,
          B.depth_mode == 2 ? "24s8" : B.depth_mode == 1 ? "16" : "none");
  return 0;
fail:
  u4_dmabuf_backend_shutdown();
  return -1;
}

int u4_dmabuf_backend_init(u4_disp_kind_t kind, int w_hint, int h_hint,
                           int *out_w, int *out_h) {
  if (kind != U4_DISP_KMSDRM && kind != U4_DISP_DMABUF_IPC) return -1;
  if (!u4_gfx_libs_load()) return -1;
  if (B.kind != U4_DISP_NONE) u4_dmabuf_backend_shutdown();
  memset(&B, 0, sizeof B);
  B.drm_fd = -1;
  B.sock = -1;
  if (kind == U4_DISP_KMSDRM)
    return kmsdrm_init(w_hint, h_hint, out_w, out_h);
  return ipc_init(w_hint, h_hint, out_w, out_h);
}

/* ================== egl_shim plumbing ================== */

void *u4_dmabuf_share_root(void) { return B.root_ctx; }

void *u4_dmabuf_create_context(void *share) {
  if (B.kind == U4_DISP_NONE) return NULL;
  return egl_create_es2_context(share);
}

int u4_dmabuf_make_current(void *ctx) {
  if (B.kind == U4_DISP_NONE) return 0;
  void *surf = (B.kind == U4_DISP_DMABUF_IPC && B.surfaceless) ? NULL : B.esurf;
  return G.eglMakeCurrent(B.edpy, surf, surf, ctx) ? 1 : 0;
}

void u4_dmabuf_destroy_context(void *ctx) {
  if (B.kind != U4_DISP_NONE && ctx && ctx != B.root_ctx)
    G.eglDestroyContext(B.edpy, ctx);
}

void *u4_dmabuf_current_context(void) {
  return B.kind != U4_DISP_NONE ? G.eglGetCurrentContext() : NULL;
}

void u4_dmabuf_present(void) {
  if (B.kind == U4_DISP_KMSDRM)
    kmsdrm_present();
  else if (B.kind == U4_DISP_DMABUF_IPC)
    ipc_present();
}

int u4_dmabuf_swap_interval(int interval) {
  if (B.kind == U4_DISP_KMSDRM && B.esurf)
    return G.eglSwapInterval(B.edpy, interval) ? 1 : 0;
  return 1; /* ipc: pacing is the host's business */
}

void *u4_dmabuf_proc_address(const char *name) {
  if (B.kind == U4_DISP_NONE || !G.eglGetProcAddress) return NULL;
  void *p = G.eglGetProcAddress(name);
  return p ? p : dlsym(RTLD_DEFAULT, name);
}

unsigned u4_dmabuf_default_fbo(void) {
  if (B.kind == U4_DISP_DMABUF_IPC)
    return B.ring[B.cur].fbo;
  return 0;
}

const char *u4_dmabuf_active_name(void) { return u4_disp_kind_name(B.kind); }

/* ================== self-test (U4_DMABUF_SELFTEST=1) ================== */

int u4_dmabuf_selftest(void) {
  if (!u4_gfx_libs_load()) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: gbm/drm/egl load\n");
    return -1;
  }
  memset(&B, 0, sizeof B);
  B.drm_fd = -1;
  B.sock = -1;

  const char *dev = disp_env_or_cfg("U4_DRM_DEVICE", "drm_device");
  const char *render = dev ? dev : "/dev/dri/renderD128";
  B.drm_fd = open(render, O_RDWR | O_CLOEXEC);
  if (B.drm_fd < 0) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: open(%s): %s\n", render,
            strerror(errno));
    goto fail;
  }
  B.gbm = G.gbm_create_device(B.drm_fd);
  if (!B.gbm) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: gbm_create_device(%s)\n", render);
    goto fail;
  }
  if (!egl_open_display(1)) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: egl display\n");
    goto fail;
  }
  G.eglBindAPI(U4_EGL_OPENGL_ES_API);
  if (!egl_choose_cfg(U4_EGL_PBUFFER_BIT, 0) &&
      !egl_choose_cfg(U4_EGL_PBUFFER_BIT, U4_EGL_DONT_CARE)) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: eglChooseConfig\n");
    goto fail;
  }
  egl_probe_fence();
  B.root_ctx = egl_create_es2_context(NULL);
  if (!B.root_ctx) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: context\n");
    goto fail;
  }
  if (G.eglMakeCurrent(B.edpy, NULL, NULL, B.root_ctx)) {
    B.surfaceless = 1;
  } else {
    int32_t attribs[] = {U4_EGL_WIDTH, 1, U4_EGL_HEIGHT, 1, U4_EGL_NONE};
    B.esurf = G.eglCreatePbufferSurface(B.edpy, B.ecfg, attribs);
    if (!B.esurf || !G.eglMakeCurrent(B.edpy, B.esurf, B.esurf, B.root_ctx)) {
      fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: make-current\n");
      goto fail;
    }
  }
  {
    const char *ven = G.eglQueryString(B.edpy, 0x3054 /* EGL_VERSION */);
    fprintf(stderr, "[display] selftest: EGL %s%s\n", ven ? ven : "?",
            B.surfaceless ? " (surfaceless ctx)" : " (pbuffer ctx)");
  }

  /* 640x480 BO -> EGLImage -> FBO -> clear -> readback -> dmabuf export */
  struct ipc_slot slot;
  if (ipc_slot_alloc(&slot, 640, 480) != 0) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: bo/import 640x480\n");
    goto fail;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, slot.fbo);
  glViewport(0, 0, slot.w, slot.h);
  glClearColor(0x20 / 255.0f, 0x40 / 255.0f, 0x80 / 255.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glFinish();
  unsigned char px[4] = {0, 0, 0, 0};
  glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
  if (abs(px[0] - 0x20) > 2 || abs(px[1] - 0x40) > 2 || abs(px[2] - 0x80) > 2) {
    fprintf(stderr,
            "[display] DMABUF_SELFTEST FAIL: readback %02x%02x%02x%02x "
            "(want ~20 40 80 ff)\n",
            px[0], px[1], px[2], px[3]);
    goto fail;
  }
  int dma = G.gbm_bo_get_fd(slot.bo);
  if (dma < 0 || slot.stride < 640 * 4) {
    fprintf(stderr, "[display] DMABUF_SELFTEST FAIL: fd=%d stride=%u\n", dma,
            slot.stride);
    if (dma >= 0) close(dma);
    goto fail;
  }
  fprintf(stderr,
          "[display] selftest: readback ok (%02x%02x%02x%02x), dmabuf fd=%d "
          "stride=%u fmt=%.4s\n",
          px[0], px[1], px[2], px[3], dma, slot.stride, (const char *)&slot.fourcc);

  /* optional: push 3 frames at a configured host */
  {
    const char *sock_path = disp_env_or_cfg("U4_DMABUF_SOCKET", "dmabuf_socket");
    if (sock_path) {
      int sock = ipc_connect_socket(sock_path);
      if (sock < 0) {
        fprintf(stderr, "[display] selftest: socket %s unreachable (frames skipped)\n",
                sock_path);
      } else {
        for (unsigned i = 0; i < 3; i++) {
          int d2 = G.gbm_bo_get_fd(slot.bo);
          u4_dmabuf_frame_msg_t msg;
          memset(&msg, 0, sizeof msg);
          memcpy(msg.magic, "U4DB", 4);
          msg.version = U4_DMABUF_PROTO_VERSION;
          msg.width = slot.w;
          msg.height = slot.h;
          msg.fourcc = slot.fourcc;
          msg.stride = slot.stride;
          msg.modifier_lo = (unsigned)(slot.mod & 0xffffffffu);
          msg.modifier_hi = (unsigned)(slot.mod >> 32);
          msg.frame_seq = i;
          if (d2 >= 0) {
            if (ipc_send_fds(sock, &msg, &d2, 1) != 0)
              fprintf(stderr, "[display] selftest: frame %u send failed\n", i);
            close(d2);
          }
          usleep(30 * 1000);
        }
        close(sock);
        fprintf(stderr, "[display] selftest: 3 frames sent to %s\n", sock_path);
      }
    }
  }
  close(dma);
  ipc_slot_teardown(&slot);
  u4_dmabuf_backend_shutdown(); /* frees ctx/egl/gbm + closes the render fd */
  fprintf(stderr, "[display] DMABUF_SELFTEST PASS (render=%s)\n", render);
  return 0;
fail:
  u4_dmabuf_backend_shutdown();
  return -1;
}

int u4_dmabuf_selftest_maybe(void) {
  const char *v = getenv("U4_DMABUF_SELFTEST");
  if (!v || !*v || strcmp(v, "0") == 0)
    return -1;
#if U4_HAVE_DMABUF
  return u4_dmabuf_selftest() == 0 ? 0 : 1;
#else
  fprintf(stderr,
          "[display] DMABUF_SELFTEST unavailable (VIDEO_BACKEND=sdl2 build)\n");
  return 2;
#endif
}
