/*
 * gl_hooks.c -- framework override table + GL hooks for the loaded game
 * libraries.
 *
 * Everything the game imports that is NOT a bionic shim (bionic_shims.c)
 * or a pthread bridge entry (pthread_bridge.c) resolves here FIRST, before
 * the dlsym(RTLD_DEFAULT) fallback in so_resolve:
 *   EGL             -> egl_shim_* (GLES2 context via SDL2)
 *   ANativeWindow / AAsset / ALooper / AInput extras -> local impls
 *   OpenSL ES       -> opensles_shim
 *   GL              -> the hooks below (viewport clamp + splash stretch,
 *                      mesh-cache entry, GLSTATS counters, texture hook)
 *   bionic-only libc bits (strlcpy/__assert2/log/property) -> wrappers
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <GLES2/gl2.h>
#include <zlib.h>

#include "so_util.h"
#include "egl_shim.h"
#include "android_shim.h"
#include "u4_plugin.h"
#include "../config/u4_config.h"

/* ---------------- liblog ---------------- */
extern volatile int sonic_game_started;

static int u4_env_on(const char *name) {
  const char *v = getenv(name);
  return v && *v && strcmp(v, "0") != 0 && strcasecmp(v, "false") != 0 &&
         strcasecmp(v, "no") != 0 && strcasecmp(v, "off") != 0;
}

static int b_log_print(int prio, const char *tag, const char *fmt, ...) {
  char msg[1024] = {0};
  va_list ap; va_start(ap, fmt);
  if (fmt)
    vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  if (u4_env_on("U4_VERBOSE_LOG") || u4_env_on("U4_ALOG")) {
    fprintf(stderr, "[ALOG:%d %s] %s\n", prio, tag ? tag : "?", msg);
  }
  return 0;
}
static int b_log_write(int prio, const char *tag, const char *text) {
  if (u4_env_on("U4_VERBOSE_LOG") || u4_env_on("U4_ALOG"))
    fprintf(stderr, "[ALOG:%d %s] %s\n", prio, tag ? tag : "?", text ? text : "");
  return 0;
}
static void b_log_assert(const char *cond, const char *tag, const char *fmt, ...) {
  fprintf(stderr, "[ALOG-ASSERT %s] cond=%s ", tag ? tag : "?", cond ? cond : "?");
  if (fmt) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
  fprintf(stderr, "\n");
}
static int b_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
  char msg[1024] = {0};
  va_list cp; va_copy(cp, ap);
  if (fmt)
    vsnprintf(msg, sizeof msg, fmt, cp);
  va_end(cp);
  if (u4_env_on("U4_VERBOSE_LOG") || u4_env_on("U4_ALOG"))
    fprintf(stderr, "[ALOG:%d %s] %s\n", prio, tag ? tag : "?", msg);
  return 0;
}

/* ---------------- bionic-only libc ---------------- */
/* glibc has no strlcpy/strlcat (BSD/bionic). Canonical implementation. */
static size_t b_strlcpy(char *dst, const char *src, size_t dsize) {
  const char *osrc = src; size_t nleft = dsize;
  if (nleft != 0) { while (--nleft != 0) { if ((*dst++ = *src++) == '\0') break; } }
  if (nleft == 0) { if (dsize != 0) *dst = '\0'; while (*src++) ; }
  return src - osrc - 1;
}
static size_t b_strlcat(char *dst, const char *src, size_t dsize) {
  const char *odst = dst; const char *osrc = src; size_t n = dsize; size_t dlen;
  while (n-- != 0 && *dst != '\0') dst++;
  dlen = dst - odst; n = dsize - dlen;
  if (n-- == 0) return dlen + strlen(src);
  while (*src != '\0') { if (n != 0) { *dst++ = *src; n--; } src++; }
  *dst = '\0';
  return dlen + (src - osrc);
}
static void b_assert2(const char *file, int line, const char *func, const char *msg) {
  fprintf(stderr, "[bionic __assert2] %s:%d %s: %s\n",
          file ? file : "?", line, func ? func : "?", msg ? msg : "?");
  abort();
}
static int b_system_property_get(const char *name, char *value) {
  (void)name; if (value) value[0] = '\0'; return 0;
}
extern const char *u4_redirect(const char *path, char *buf, size_t bufsz);
static int my_stat(const char *path, void *buf) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  return stat(path, (struct stat *)buf);
}
static int my_lstat(const char *path, void *buf) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  return lstat(path, (struct stat *)buf);
}
extern FILE *u4_fopen64_pub(const char *, const char *);
extern int u4_open_redirected(const char *, int);
extern int u4_mkdir_pub(const char *, int);
extern int u4_unlink_pub(const char *);
extern int u4_rename_pub(const char *, const char *);
extern int u4_rmdir_pub(const char *);
extern int u4_access(const char *, int);
int my_stat64(const char *path, void *buf) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  return stat(path, (struct stat *)buf);
}
int my_lstat64(const char *path, void *buf) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  return lstat(path, (struct stat *)buf);
}
static int my_fstat(int fd, void *buf) {
  return fstat(fd, (struct stat *)buf);
}
/* bionic uses __errno() (returns int*); glibc uses __errno_location */
static int *b_errno(void) {
  static int *(*real)(void) = NULL;
  if (!real) real = (int *(*)(void))dlsym(RTLD_DEFAULT, "__errno_location");
  return real ? real() : NULL;
}
/* __stack_chk_fail: no-op (the bionic canary's TLS slot does not line up
 * with glibc's, so real validation is impossible anyway) */
static void my_stack_chk_fail(void) { /* no-op */ }

/* ---------------- ANativeWindow ---------------- */
extern int sonic_screen_w, sonic_screen_h; /* real resolution (egl_shim) */
static ANativeWindow *aw_fromSurface(void *env, void *surface) {
  (void)env; (void)surface; return android_shim_get_window();
}
static void aw_acquire(void *w) { (void)w; }
static void aw_release(void *w) { (void)w; }
static int  aw_getWidth(void *w)  { (void)w; return sonic_screen_w; }
static int  aw_getHeight(void *w) { (void)w; return sonic_screen_h; }
static int  aw_getFormat(void *w) { (void)w; return 1; /* WINDOW_FORMAT_RGBA_8888 */ }
static int  aw_setBuffersGeometry(void *w, int x, int y, int f) {
  (void)w; (void)x; (void)y; (void)f; return 0;
}

/* ---------------- AAsset / AAssetManager / AAssetDir ----------------
 * The game reads assets/* through AAssetManager. We serve from a real
 * directory on the device (extracted from the APK). Base via [game]
 * assets_dir / U4_ASSETS, default "assets". */
typedef struct { FILE *fp; long len; char path[640]; } ShAsset;
typedef struct { DIR *d; char base[640]; struct dirent *cur; } ShAssetDir;

static const char *assets_base(void) {
  return u4_config_str("game", "assets_dir",
                       getenv("U4_ASSETS") && *getenv("U4_ASSETS")
                           ? getenv("U4_ASSETS") : "assets");
}
static void *aam_fromJava(void *env, void *obj) { (void)env; (void)obj; return (void *)1; }
static void *aam_open(void *mgr, const char *fn, int mode) {
  (void)mgr; (void)mode;
  char path[1024];
  snprintf(path, sizeof(path), "%s/%s", assets_base(), fn);
  FILE *fp = fopen(path, "rb");
  if (!fp) { fprintf(stderr, "[AAsset] MISS %s\n", path); return NULL; }
  ShAsset *a = calloc(1, sizeof(ShAsset));
  a->fp = fp; fseek(fp, 0, SEEK_END); a->len = ftell(fp); fseek(fp, 0, SEEK_SET);
  snprintf(a->path, sizeof(a->path), "%s", path);
  return a;
}
static int  aa_read(void *h, void *buf, size_t n) {
  ShAsset *a = h; if (!a) return -1; return (int)fread(buf, 1, n, a->fp);
}
static long aa_seek(void *h, long off, int wh) {
  ShAsset *a = h; if (!a) return -1; fseek(a->fp, off, wh); return ftell(a->fp);
}
static long aa_seek64(void *h, long off, int wh) { return aa_seek(h, off, wh); }
static long aa_getLength(void *h)   { ShAsset *a = h; return a ? a->len : 0; }
static long aa_getRemaining(void *h){ ShAsset *a = h; return a ? a->len - ftell(a->fp) : 0; }
static void aa_close(void *h)       { ShAsset *a = h; if (a) { fclose(a->fp); free(a); } }
static int  aa_openFd(void *h, long *start, long *len) {
  ShAsset *a = h; if (!a) return -1;
  if (start) *start = 0; if (len) *len = a->len;
  fflush(a->fp); return dup(fileno(a->fp));
}
static void *aam_openDir(void *mgr, const char *dirn) {
  (void)mgr;
  char path[1024];
  snprintf(path, sizeof(path), "%s/%s", assets_base(), dirn ? dirn : "");
  DIR *d = opendir(path);
  if (!d) return NULL;
  ShAssetDir *ad = calloc(1, sizeof(ShAssetDir));
  ad->d = d; snprintf(ad->base, sizeof(ad->base), "%s", path);
  return ad;
}
static const char *aad_getNext(void *h) {
  ShAssetDir *ad = h; if (!ad) return NULL;
  struct dirent *e;
  while ((e = readdir(ad->d))) {
    if (e->d_name[0] == '.') continue;
    return e->d_name;
  }
  return NULL;
}
static void aad_close(void *h) { ShAssetDir *ad = h; if (ad) { closedir(ad->d); free(ad); } }

/* ---------------- ALooper extras ---------------- */
static int  al_pollOnce(int t, int *fd, int *ev, void **data) { return ALooper_pollAll(t, fd, ev, data); }
static void *al_forThread(void) { return (void *)1; }
static void al_acquire(void *l) { (void)l; }
static void al_release(void *l) { (void)l; }
static void al_removeFd(void *l, int fd) { (void)l; (void)fd; }
static void al_wake(void *l) { (void)l; }

/* ---------------- AInput extras ---------------- */
static int  aie_getDeviceId(void *e) { (void)e; return 0; }
static int  ame_getButtonState(void *e) { (void)e; return 0; }

/* ---------------- pthread attr (large stack for bionic 1MB+) ---------------- */
static int my_attr_setstacksize(void *attr, size_t sz) {
  static int (*real)(void *, size_t) = NULL;
  if (!real) real = (int (*)(void *, size_t))dlsym(RTLD_DEFAULT, "pthread_attr_setstacksize");
  if (sz < 512 * 1024) sz = 512 * 1024;
  return real ? real(attr, sz) : 0;
}

/* ---------------- OpenSL ES interface IDs ---------------- */
extern uint32_t slCreateEngine_shim(void **, uint32_t, const void *, uint32_t,
                                    const void *, const void *);
extern const void *sl_IID_ENGINE, *sl_IID_PLAY, *sl_IID_VOLUME,
    *sl_IID_BUFFERQUEUE;
static const void *SL_IID_ENGINE_v, *SL_IID_PLAY_v, *SL_IID_RECORD_v,
    *SL_IID_VOLUME_v, *SL_IID_BUFFERQUEUE_v, *SL_IID_ANDROIDSIMPLEBUFFERQUEUE_v,
    *SL_IID_ANDROIDCONFIGURATION_v = "ACFG";
__attribute__((constructor)) static void sl_iid_init(void) {
  SL_IID_ENGINE_v = sl_IID_ENGINE;
  SL_IID_PLAY_v = sl_IID_PLAY;
  SL_IID_VOLUME_v = sl_IID_VOLUME;
  SL_IID_RECORD_v = "RECORD";
  SL_IID_BUFFERQUEUE_v = sl_IID_BUFFERQUEUE;
  SL_IID_ANDROIDSIMPLEBUFFERQUEUE_v = sl_IID_BUFFERQUEUE;
}

/* ---------------- stdio bridge (stdio_shim.c) ---------------- */
extern size_t b_fwrite(const void *, size_t, size_t, void *);
extern void *b_fopen(const char *, const char *);
extern size_t b_fread(void *, size_t, size_t, void *);
extern int b_fputs(const char *, void *);
extern int b_fputc(int, void *);
extern int b_fgetc(void *);
extern int b_fseek(void *, long, int);
extern long b_ftell(void *);
extern int b_fflush(void *);
extern int b_fclose(void *);

/* memcpy/memmove with a diagnostic guard: log and protect NULL dest/src
 * (early crashes in std::string init become visible and survivable). */
static int u4_memcpy_log(void) {
  static int enabled = -1;
  if (enabled < 0)
    enabled = u4_env_on("U4_VERBOSE_LOG") || u4_env_on("U4_MEMCPYLOG");
  return enabled;
}
static void *my_memcpy(void *d, const void *s, size_t n) {
  if ((uintptr_t)d < 0x1000 || (uintptr_t)s < 0x1000) {
    static int z = 0;
    if (u4_memcpy_log() && z < 40) {
      fprintf(stderr, "[MEMCPY-NULL] dest=%p src=%p n=%zu ret=%p\n",
              d, s, n, __builtin_return_address(0));
      z++;
    }
    return d; /* survive (do not copy) */
  }
  return memcpy(d, s, n);
}
static void *my_memmove(void *d, const void *s, size_t n) {
  if ((uintptr_t)d < 0x1000 || (uintptr_t)s < 0x1000) return d;
  return memmove(d, s, n);
}
static void *my_memcpy_chk(void *d, const void *s, size_t n, size_t dn) {
  (void)dn; return my_memcpy(d, s, n);
}
/* __aeabi_memcpy: void(void*,const void*,size_t) — same args as memcpy */
static void my_aeabi_memcpy(void *d, const void *s, size_t n) { my_memcpy(d, s, n); }
static void my_aeabi_memmove(void *d, const void *s, size_t n) { my_memmove(d, s, n); }
/* __aeabi_memset: void(void*, size_t n, int c) — ORDER differs from memset */
static void my_aeabi_memset(void *d, size_t n, int c) {
  if ((uintptr_t)d < 0x1000) return;
  memset(d, c, n);
}

static unsigned egl_releasethread_stub(void) { return 1u; }

/* ---------------- GL statistics (U4_GLSTATS=1) ----------------
 * Opt-in per-second GL call counters, ticked from SwapBuffers so the
 * window matches the HUD cadence. Zero cost when off (one cached flag
 * test per hooked call). U4_DRAW_TOP=1 adds a per-window draw ranking
 * (glDrawElements index counts per count key) so the log answers which
 * draws emit the bulk of the vertices. */
static int g_gllog = -1;
static int gllog_on(void) { if (g_gllog<0) g_gllog = getenv("U4_GLLOG")?1:0; return g_gllog; }
static void *rgl(const char *n) { return dlsym(RTLD_DEFAULT, n); }
void *u4_rgl(const char *n) { return rgl(n); } /* public for the cursor draw */
extern volatile unsigned long sonic_frame_for_imports;
static int g_glstats = -1;
static struct {
  unsigned long draw_el, draw_ar, verts, bindfb, bindfb0, copytex, readpx;
  unsigned long mesh_hit, mesh_miss;
} g_gst;
static int glstats_on(void) {
  if (g_glstats < 0) g_glstats = getenv("U4_GLSTATS") ? 1 : 0;
  return g_glstats;
}
static struct {
  struct { int count; unsigned long n; int done; } kind[128];
  int n_kinds;
} g_top;
static int drawtop_on(void) {
  static int v = -1;
  if (v < 0) v = getenv("U4_DRAW_TOP") ? 1 : 0;
  return v;
}
static void drawtop_note(int count) {
  if (!drawtop_on() || count <= 0) return;
  for (int i = 0; i < g_top.n_kinds; i++) {
    if (g_top.kind[i].count == count) {
      g_top.kind[i].n++;
      return;
    }
  }
  if (g_top.n_kinds < 128) {
    g_top.kind[g_top.n_kinds].count = count;
    g_top.kind[g_top.n_kinds].n = 1;
    g_top.n_kinds++;
    return;
  }
  /* full: evict the least-emitted entry — scenes can mix hundreds of
   * distinct counts and dropping them hides the big averages */
  unsigned long min_v = ~0ul;
  int victim = 0;
  for (int i = 0; i < g_top.n_kinds; i++) {
    unsigned long e = g_top.kind[i].n * (unsigned long)g_top.kind[i].count;
    if (e < min_v) { min_v = e; victim = i; }
  }
  g_top.kind[victim].count = count;
  g_top.kind[victim].n = 1;
}
void u4_glstats_tick(void) {
  static double t0 = -1.0;
  static unsigned long swaps;
  if (!glstats_on()) return;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
  if (t0 < 0.0) { t0 = now; return; }
  swaps++;
  double dt = now - t0;
  if (dt < 1.0) return;
  fprintf(stderr,
          "[GLSTATS] fps=%.1f dc=%lu(el)+%lu(ar) verts=%lu fbB=%lu(fbo0:%lu) "
          "copyTex=%lu readPx=%lu mesh=%lu/%lu\n",
          (double)swaps / dt, g_gst.draw_el, g_gst.draw_ar, g_gst.verts,
          g_gst.bindfb, g_gst.bindfb0, g_gst.copytex, g_gst.readpx,
          g_gst.mesh_hit, g_gst.mesh_miss);
  if (drawtop_on() && g_top.n_kinds) {
    /* rank the aggregated draws by emitted indices */
    for (int pass = 0; pass < 8 && pass < g_top.n_kinds; pass++) {
      int best = -1;
      for (int i = 0; i < g_top.n_kinds; i++) {
        if (g_top.kind[i].done) continue;
        if (best < 0 ||
            g_top.kind[i].n * g_top.kind[i].count >
                g_top.kind[best].n * g_top.kind[best].count)
          best = i;
      }
      if (best < 0) break;
      g_top.kind[best].done = 1;
      fprintf(stderr, "[DRAWTOP] count=%5d x%4lu -> %lu idx\n",
              g_top.kind[best].count,
              g_top.kind[best].n,
              g_top.kind[best].n * (unsigned long)g_top.kind[best].count);
    }
    memset(&g_top, 0, sizeof g_top);
  }
  memset(&g_gst, 0, sizeof g_gst);
  swaps = 0;
  t0 = now;
}
static int g_glerr = -1;
static int glerr_on(void){ if(g_glerr<0) g_glerr=getenv("U4_GLERR")?1:0; return g_glerr; }
static unsigned (*p_glGetError)(void);
static unsigned (*p_glCheckFB)(unsigned);
static void glerr_check(const char*tag){
  if(!glerr_on()) return;
  if(!p_glGetError) p_glGetError=rgl("glGetError");
  if(!p_glCheckFB) p_glCheckFB=rgl("glCheckFramebufferStatus");
  unsigned e=p_glGetError?p_glGetError():0;
  if(e){ static unsigned long n=0; if(n++<40){
    unsigned st=p_glCheckFB?p_glCheckFB(0x8D40):0;
    fprintf(stderr,"[GLERR] %s err=0x%x fbStatus=0x%x\n",tag,e,st);} }
}

static unsigned g_cur_fbo, g_cur_prog, g_cur_active_unit, g_cur_tex2d[8];
static int g_depth_test = -1, g_cull_face = -1, g_blend = -1, g_scissor = -1;
static int g_depth_mask = 1, g_color_mask[4] = {1, 1, 1, 1};
static unsigned g_depth_func, g_cull_mode, g_blend_src, g_blend_dst, g_blend_src_a, g_blend_dst_a;
static int g_viewport[4];

/* The engine's window framebuffer: FBO 0 on window-surface backends, the
 * DMA-BUF ring FBO on the IPC backend. One cached call, zero cost on the
 * SDL2 path (default_fbo()==0 there). */
static int u4_fb_is_default(int target) {
  unsigned df = u4_display_default_fbo();
  return target == 0 || (df && (unsigned)target == df);
}

static void my_glBindFramebuffer(unsigned t, unsigned fb) {
  static void(*r)(unsigned,unsigned); if(!r)r=rgl("glBindFramebuffer");
  if (t == 0x8D40) {
    /* DMA-BUF IPC backend: the window framebuffer is the ring FBO —
     * redirect so Unity renders seamlessly into the scanout buffer */
    if (fb == 0) {
      unsigned df = u4_display_default_fbo();
      if (df) fb = df;
    }
    g_cur_fbo = fb;
  }
  if (glstats_on()) { g_gst.bindfb++; if (fb == 0) g_gst.bindfb0++; }
  if (gllog_on()) { static int z=0; if(z<60){fprintf(stderr,"[GL] BindFramebuffer(0x%x, fbo=%u)\n",t,fb);z++;} }
  r(t,fb);
}
static void my_glClearColor(float a,float b,float c,float d){
  static void(*r)(float,float,float,float); if(!r)r=rgl("glClearColor");
  if (gllog_on()) { static int z=0; if(z<30){fprintf(stderr,"[GL] ClearColor(%.2f,%.2f,%.2f,%.2f)\n",a,b,c,d);z++;} }
  r(a,b,c,d);
}
static void my_glClear(unsigned m){
  static void(*r)(unsigned); if(!r)r=rgl("glClear");
  if (gllog_on()) { static unsigned long n=0; if((n++ % 120)==0)fprintf(stderr,"[GL] Clear mask=0x%x (#%lu)\n",m,n); }
  r(m);
}
/* glCopyTexSubImage2D / glReadPixels: the two screen-readback paths
 * Unity's image effects lean on. GLSTATS counts them; U4_COPYTEX_DIAG=1
 * logs the first 12 calls (geometry + bound FBO) for source
 * identification. Dropping the copy outright breaks the consumers that
 * depend on the grab — DIAG only. */
static void my_glCopyTexSubImage2D(unsigned tgt,int lvl,int xo,int yo,int x,int y,int w,int h){
  static void(*r)(unsigned,int,int,int,int,int,int,int); if(!r)r=rgl("glCopyTexSubImage2D");
  if (glstats_on()) g_gst.copytex++;
  static int mode=-1,diag_n;
  if(mode<0){
    const char*d=getenv("U4_COPYTEX_DIAG");
    mode=(d&&*d&&strcmp(d,"0")!=0)?1:0;
  }
  if(mode==1&&diag_n<12){
    static void(*gi)(unsigned,int*); if(!gi)gi=rgl("glGetIntegerv");
    GLint fb=0; if(gi)gi(0x8CA6/*GL_FRAMEBUFFER_BINDING*/,&fb);
    fprintf(stderr,"[COPYTEX#%d] tgt=0x%x lvl=%d dst(%d,%d) %dx%d fb=%u\n",
            diag_n,tgt,lvl,xo,yo,w,h,(unsigned)fb);
    diag_n++;
  }
  r(tgt,lvl,xo,yo,x,y,w,h);
}
static void my_glReadPixels(int x,int y,int w,int h,unsigned fmt,unsigned t,void*p){
  static void(*r)(int,int,int,int,unsigned,unsigned,void*); if(!r)r=rgl("glReadPixels");
  if (glstats_on()) g_gst.readpx++;
  r(x,y,w,h,fmt,t,p);
}
static unsigned my_glCheckFramebufferStatus(unsigned t){
  if(!p_glCheckFB) p_glCheckFB=rgl("glCheckFramebufferStatus");
  unsigned st=p_glCheckFB(t);
  if(glerr_on() && st!=0x8CD5){ static int z=0; if(z++<40)
    fprintf(stderr,"[GLERR] CheckFramebufferStatus(0x%x)=0x%x INCOMPLETE!\n",t,st); }
  return st;
}
static void my_glRenderbufferStorage(unsigned t,unsigned ifmt,int w,int h){
  static void(*r)(unsigned,unsigned,int,int); if(!r)r=rgl("glRenderbufferStorage");
  if(glerr_on()){static int z=0; if(z++<30)
    fprintf(stderr,"[FBO] RenderbufferStorage ifmt=0x%x %dx%d\n",ifmt,w,h);}
  r(t,ifmt,w,h);
}
static void my_glDrawElements(unsigned md,int c,unsigned t,const void*i){
  static void(*r)(unsigned,int,unsigned,const void*); if(!r)r=rgl("glDrawElements");
  if (glstats_on()) { g_gst.draw_el++; g_gst.verts += (unsigned long)c; }
  drawtop_note(c);
  if (gllog_on()) { static unsigned long n=0; if((n++ % 500)==0)fprintf(stderr,"[GL] DrawElements #%lu count=%d\n",n,c); }
  if (!egl_shim_draw_cached(md,c,t,i)) {
    if (glstats_on()) g_gst.mesh_miss++;
    r(md,c,t,i);
  } else if (glstats_on()) g_gst.mesh_hit++;
  glerr_check("DrawElements");
}
static void my_glDrawArrays(unsigned md,int f,int c){
  static void(*r)(unsigned,int,int); if(!r)r=rgl("glDrawArrays");
  if (glstats_on()) { g_gst.draw_ar++; g_gst.verts += (unsigned long)c; }
  if (gllog_on()) { static unsigned long n=0; if((n++ % 500)==0)fprintf(stderr,"[GL] DrawArrays #%lu count=%d\n",n,c); }
  r(md,f,c);
  glerr_check("DrawArrays");
}
static void my_glTexImage2D(unsigned t,int l,int ifmt,int w,int h,int b,unsigned fmt,unsigned ty,const void*p){
  static void(*r)(unsigned,int,int,int,int,int,unsigned,unsigned,const void*);
  if(!r)r=rgl("glTexImage2D");
  if(glerr_on()){static int z=0; if(z++<80)
    fprintf(stderr,"%s TexImage2D ifmt=0x%x %dx%d fmt=0x%x type=0x%x data=%p\n",
            p ? "[TEX]" : "[FBO]", ifmt,w,h,fmt,ty,p);}
  /* plugin texture hook: the game plugin may fully replace the upload
   * (e.g. substitute a known CPU-expanded atlas with a compressed one). */
  if (p && !l && !b && u4_plugin_impl.on_teximage2d &&
      u4_plugin_impl.on_teximage2d(w, h, l, ifmt, fmt, ty,
                                   (const unsigned char *)p))
    return;
  r(t,l,ifmt,w,h,b,fmt,ty,p);
  glerr_check("TexImage2D");
}
static void my_glCompressedTexImage2D(unsigned t,int l,unsigned ifmt,int w,int h,
                                      int b,int imageSize,const void*p){
  static void(*r)(unsigned,int,unsigned,int,int,int,int,const void*);
  if(!r)r=rgl("glCompressedTexImage2D");
  if(glerr_on()){static int z=0; if(z++<120)
    fprintf(stderr,"[CTEX] CompressedTexImage2D ifmt=0x%x %dx%d size=%d data=%p\n",
            ifmt,w,h,imageSize,p);}
  r(t,l,ifmt,w,h,b,imageSize,p);
  glerr_check("CompressedTexImage2D");
}
static void my_glUseProgram(unsigned p){
  static void(*r)(unsigned); if(!r)r=rgl("glUseProgram");
  g_cur_prog = p;
  if(glerr_on()){static int z=0; if(z++<120)
    fprintf(stderr,"[GL] UseProgram(%u)\n",p);}
  r(p);
  glerr_check("UseProgram");
}
static void my_glBindTexture(unsigned t,unsigned tex){
  static void(*r)(unsigned,unsigned); if(!r)r=rgl("glBindTexture");
  if (t == 0x0DE1 && g_cur_active_unit < 8) g_cur_tex2d[g_cur_active_unit] = tex;
  if(glerr_on()){static int z=0; if(z++<160)
    fprintf(stderr,"[GL] BindTexture(target=0x%x, tex=%u)\n",t,tex);}
  r(t,tex);
}
static void my_glActiveTexture(unsigned tex){
  static void(*r)(unsigned); if(!r)r=rgl("glActiveTexture");
  if (tex >= 0x84C0 && tex < 0x84C8) g_cur_active_unit = tex - 0x84C0;
  r(tex);
}
static void my_glEnable(unsigned cap){
  static void(*r)(unsigned); if(!r)r=rgl("glEnable");
  if (cap == 0x0B71) g_depth_test = 1;
  else if (cap == 0x0B44) g_cull_face = 1;
  else if (cap == 0x0BE2) g_blend = 1;
  else if (cap == 0x0C11) g_scissor = 1;
  r(cap);
}
static void my_glDisable(unsigned cap){
  static void(*r)(unsigned); if(!r)r=rgl("glDisable");
  if (cap == 0x0B71) g_depth_test = 0;
  else if (cap == 0x0B44) g_cull_face = 0;
  else if (cap == 0x0BE2) g_blend = 0;
  else if (cap == 0x0C11) g_scissor = 0;
  r(cap);
}
static void my_glColorMask(unsigned char r0,unsigned char g,unsigned char b,unsigned char a){
  static void(*r)(unsigned char,unsigned char,unsigned char,unsigned char); if(!r)r=rgl("glColorMask");
  g_color_mask[0] = !!r0; g_color_mask[1] = !!g; g_color_mask[2] = !!b; g_color_mask[3] = !!a;
  r(r0,g,b,a);
}
static void my_glDepthMask(unsigned char v){
  static void(*r)(unsigned char); if(!r)r=rgl("glDepthMask");
  g_depth_mask = !!v;
  r(v);
}
static void my_glDepthFunc(unsigned f){
  static void(*r)(unsigned); if(!r)r=rgl("glDepthFunc");
  g_depth_func = f;
  r(f);
}
static void my_glCullFace(unsigned m){
  static void(*r)(unsigned); if(!r)r=rgl("glCullFace");
  g_cull_mode = m;
  r(m);
}
static void my_glBlendFunc(unsigned s,unsigned d){
  static void(*r)(unsigned,unsigned); if(!r)r=rgl("glBlendFunc");
  g_blend_src = s; g_blend_dst = d; g_blend_src_a = s; g_blend_dst_a = d;
  r(s,d);
}
static void my_glBlendFuncSeparate(unsigned sr,unsigned dr,unsigned sa,unsigned da){
  static void(*r)(unsigned,unsigned,unsigned,unsigned); if(!r)r=rgl("glBlendFuncSeparate");
  g_blend_src = sr; g_blend_dst = dr; g_blend_src_a = sa; g_blend_dst_a = da;
  r(sr,dr,sa,da);
}
int u4_logic_w = 640, u4_logic_h = 640; /* the game's virtual canvas
 * (SetResolution request seen at glViewport) — input coords must map
 * into it */

/* splash-window logging + fullscreen stretch. While the engine's native
 * screen is still the small boot default (first ~720 frames: splash +
 * early menu), stretch in-bounds sub-rect WINDOW viewports to fullscreen
 * so the splash fills the panel. FBO viewports always fail the FB==0
 * check and are never touched. [video] splash_fix=0 (or U4_SPLASHFIX=0)
 * disables. */
static double u4_vplog_t0 = 0;
static double u4_vplog_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  if (!u4_vplog_t0) u4_vplog_t0 = ts.tv_sec + ts.tv_nsec * 1e-9;
  return ts.tv_sec + ts.tv_nsec * 1e-9 - u4_vplog_t0;
}
static int u4_splash_vp_enabled(void) {
  static int on = -1;
  if (on < 0)
    on = u4_config_bool("video", "splash_fix", 1);
  return on;
}
static int u4_splash_vp_fullscreen(int *x, int *y, int *w, int *h) {
  extern int sonic_screen_w, sonic_screen_h;
  extern volatile unsigned long sonic_frame_for_imports;
  if (!u4_splash_vp_enabled() || sonic_frame_for_imports >= 720)
    return 0;
  if (*w <= 0 || *h <= 0 || *x < 0 || *y < 0 ||
      *x + *w > sonic_screen_w || *y + *h > sonic_screen_h ||
      (*w >= sonic_screen_w && *h >= sonic_screen_h))
    return 0;
  static void (*gi)(unsigned, int *);
  if (!gi) gi = rgl("glGetIntegerv");
  int target = -1;
  if (!gi || (gi(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &target),
              !u4_fb_is_default(target)))
    return 0;
  static int n = 0;
  if (n++ < 12)
    fprintf(stderr, "[splash-vp %.2f] %d,%d %dx%d -> 0,0,%d,%d (f=%lu)\n",
            u4_vplog_now(), *x, *y, *w, *h, sonic_screen_w, sonic_screen_h,
            (unsigned long)sonic_frame_for_imports);
  *x = 0; *y = 0; *w = sonic_screen_w; *h = sonic_screen_h;
  return 1;
}
/* libunity resolves its RENDER-thread glViewport via dlsym (its PLT
 * import only fires a handful of times at init) — override dlsym so the
 * wrapper reaches that path too. Everything else passes straight
 * through. */
static void (*u4_engine_real_vp)(int, int, int, int);
static void u4_engine_vp(int x, int y, int w, int h) {
  u4_splash_vp_fullscreen(&x, &y, &w, &h);
  if (u4_engine_real_vp) u4_engine_real_vp(x, y, w, h);
}
static void *my_dlsym_splash(void *handle, const char *name) {
  static void *(*real)(void *, const char *);
  if (!real) real = (void *(*)(void *, const char *))dlsym(RTLD_DEFAULT, "dlsym");
  if (name && strcmp(name, "glViewport") == 0 && u4_splash_vp_enabled()) {
    if (!u4_engine_real_vp && real) u4_engine_real_vp =
        (void (*)(int, int, int, int))real(handle, name);
    if (u4_engine_real_vp) return (void *)u4_engine_vp;
  }
  return real ? real(handle, name) : NULL;
}
static void my_glViewport(int x,int y,int w,int h){
  static void(*r)(int,int,int,int); if(!r)r=rgl("glViewport");
  extern int sonic_screen_w, sonic_screen_h;
  if (getenv("U4_VPLOG")) {
    static int fb0n = 0, othern = 0;
    int target = -1;
    static void (*gi)(unsigned, int *);
    if (!gi) gi = rgl("glGetIntegerv");
    if (gi) gi(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &target);
    if (u4_fb_is_default(target) && fb0n < 200)
      fprintf(stderr, "[vplog %.2f] FB0 viewport %d,%d %dx%d (screen %dx%d)\n",
              u4_vplog_now(), x, y, w, h, sonic_screen_w, sonic_screen_h), fb0n++;
    else if (target != 0 && othern < 12)
      fprintf(stderr, "[vplog %.2f] fbo%d viewport %d,%d %dx%d\n",
              u4_vplog_now(), target, x, y, w, h), othern++;
  }
  /* Only the window framebuffer is constrained by the LCD. Render
   * textures (scene cameras, shadows, postprocessing) keep their own
   * dimensions. */
  if (y < 0 || y + h > sonic_screen_h || x < 0 || x + w > sonic_screen_w) {
    int target = 0;
    static void (*get_integer)(unsigned, int *);
    if (!get_integer) get_integer = rgl("glGetIntegerv");
    get_integer(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &target);
    if (u4_fb_is_default(target)) {
      static int n = 0;
      if (n++ < 8)
        fprintf(stderr, "[viewport] fix %d,%d,%d,%d -> 0,0,%d,%d\n",
                x, y, w, h, sonic_screen_w, sonic_screen_h);
      if (w > 0 && h > 0) { u4_logic_w = w; u4_logic_h = h; }
      x = 0; y = 0; w = sonic_screen_w; h = sonic_screen_h;
    }
  } else if (u4_splash_vp_fullscreen(&x, &y, &w, &h)) {
    /* in-bounds sub-rect window viewport during the splash window —
     * stretched above; nothing else to do here. */
  }
  g_viewport[0]=x; g_viewport[1]=y; g_viewport[2]=w; g_viewport[3]=h;
  r(x,y,w,h);
}
static void my_glFramebufferTexture2D(unsigned t,unsigned att,unsigned tt,unsigned tex,int l){
  static void(*r)(unsigned,unsigned,unsigned,unsigned,int); if(!r)r=rgl("glFramebufferTexture2D");
  if(glerr_on()){static int z=0; if(z++<30)
    fprintf(stderr,"[FBO] FramebufferTexture2D att=0x%x textarget=0x%x tex=%u\n",att,tt,tex);}
  r(t,att,tt,tex,l);
}
static void my_glFramebufferRenderbuffer(unsigned t,unsigned att,unsigned rt,unsigned rb){
  static void(*r)(unsigned,unsigned,unsigned,unsigned); if(!r)r=rgl("glFramebufferRenderbuffer");
  if(glerr_on()){static int z=0; if(z++<30)
    fprintf(stderr,"[FBO] FramebufferRenderbuffer att=0x%x rb=%u\n",att,rb);}
  r(t,att,rt,rb);
}

/* __gnu_Unwind_Find_exidx: delegate to the host implementation. The
 * custom-loaded arenas are not in ld-linux's module list, so exceptions
 * raised from inside them cannot find their .ARM.exidx through the
 * normal path — games that need full C++ exception unwinding rely on
 * the b_setjmp/b_longjmp bridge instead (see bionic_shims.c). */
static void *my_find_exidx(uintptr_t pc, int *pcount) {
  (void)pc;
  static void *(*real)(uintptr_t, int *) = NULL;
  static int tried = 0;
  if (!tried) { tried = 1; real = dlsym(RTLD_DEFAULT, "__gnu_Unwind_Find_exidx"); }
  if (real && real != (void *)my_find_exidx) return real(pc, pcount);
  if (pcount) *pcount = 0;
  return NULL;
}

/* egl_shim calls this to allow GL overrides; without an override the
 * game uses the device's GLES2 directly — NULL = use the real function. */
void *u4_gl_proc_override(const char *name) {
  if (name && strcmp(name, "glDrawElements") == 0) return (void *)my_glDrawElements;
  if (name && strcmp(name, "glTexImage2D") == 0) return (void *)my_glTexImage2D;
  if (name && strcmp(name, "glViewport") == 0) return (void *)my_glViewport;
  return NULL;
}

/* ---- bionic-compat extras: NDK-era fortify _chk + helpers that glibc
   lacks (or exports with a different ABI). Wrappers -> real libc. ---- */
static size_t b_strlen_chk(const char *s, size_t n) { (void)n; return strlen(s); }
static char  *b_strchr_chk(const char *s, int c, size_t n) { (void)n; return strchr(s, c); }
static char  *b_strrchr_chk(const char *s, int c, size_t n) { (void)n; return strrchr(s, c); }
static char  *b_strncpy_chk2(char *d, const char *s, size_t n, size_t dn) { (void)dn; return strncpy(d, s, n); }
static void   b_FD_SET_chk(int fd, fd_set *set, size_t n) { (void)n; if (fd >= 0) FD_SET(fd, set); }
static void   b_FD_CLR_chk(int fd, fd_set *set, size_t n) { (void)n; if (fd >= 0) FD_CLR(fd, set); }
static int    b_FD_ISSET_chk(int fd, fd_set *set, size_t n) { (void)n; return (fd >= 0) ? FD_ISSET(fd, set) : 0; }
static void   b_android_set_abort_message(const char *m) { if (m) fprintf(stderr, "[android_abort] %s\n", m); }
/* setjmp ABI bridge — a bionic ARM32 jmp_buf is a 104-byte AAPCS snapshot
 * (r4-r11, sp, lr + d8-d15); glibc's setjmp writes a 392-byte layout that
 * poisons whatever follows the caller's 268-byte context object. The
 * naked forms snapshot ONLY the 104 bytes and never spill past the end. */
__attribute__((naked)) int b_setjmp(void) {
  __asm__ volatile("stmia r0!, {r4-r11}\n"
                   "str sp, [r0], #4\n"
                   "str lr, [r0], #4\n"
                   "vstmia r0!, {d8-d15}\n"
                   "mov r0, #0\n"
                   "bx lr\n");
}
__attribute__((naked)) int b_sigsetjmp(void) {
  /* no sigmask save/restore needed in our environment; same 104B snapshot */
  __asm__ volatile("stmia r0!, {r4-r11}\n"
                   "str sp, [r0], #4\n"
                   "str lr, [r0], #4\n"
                   "vstmia r0!, {d8-d15}\n"
                   "mov r0, #0\n"
                   "bx lr\n");
}
__attribute__((naked)) void b_longjmp(void) {
  __asm__ volatile("cmp r1, #0\n"
                   "moveq r1, #1\n"
                   "ldmia r0!, {r4-r11}\n"
                   "ldr sp, [r0], #4\n"
                   "ldr lr, [r0], #4\n"
                   "vldmia r0!, {d8-d15}\n"
                   "mov r0, r1\n"
                   "bx lr\n");
}
/* C wrapper: naked code can't be called through a function pointer with
   extra bookkeeping; the restored sp/lr come from the jmp_buf, so our
   extra frame is irrelevant. */
void b_longjmp_w(void *env, int val) {
  ((void (*)(void *, int))b_longjmp)(env, val);
}
/* funopen: resolved at RUNTIME via dlsym (the device glibc has it;
   a link-time dependency fails on some sysroots). */
static FILE *b_funopen(const void *c, void *r, void *w, void *s, void *cl) {
  static FILE *(*real)(const void *, void *, void *, void *, void *) = NULL;
  if (!real) real = (FILE *(*)(const void *, void *, void *, void *, void *))
                    dlsym(RTLD_DEFAULT, "funopen");
  return real ? real(c, r, w, s, cl) : NULL;
}

/* ---------------- the override table ---------------- */
DynLibFunction u4_framework_overrides[] = {
    /* bionic-compat extras (NDK fortify/_chk + helpers) */
    {"__strlen_chk", (uintptr_t)b_strlen_chk},
    {"__strchr_chk", (uintptr_t)b_strchr_chk},
    {"__strrchr_chk", (uintptr_t)b_strrchr_chk},
    {"__strncpy_chk2", (uintptr_t)b_strncpy_chk2},
    {"__FD_SET_chk", (uintptr_t)b_FD_SET_chk},
    {"__FD_CLR_chk", (uintptr_t)b_FD_CLR_chk},
    {"__FD_ISSET_chk", (uintptr_t)b_FD_ISSET_chk},
    {"android_set_abort_message", (uintptr_t)b_android_set_abort_message},
    {"funopen", (uintptr_t)b_funopen},
    {"setjmp", (uintptr_t)b_setjmp},
    {"_setjmp", (uintptr_t)b_setjmp},
    {"__setjmp", (uintptr_t)b_setjmp},
    {"sigsetjmp", (uintptr_t)b_sigsetjmp},
    {"__sigsetjmp", (uintptr_t)b_sigsetjmp},
    {"longjmp", (uintptr_t)b_longjmp_w},
    {"_longjmp", (uintptr_t)b_longjmp_w},
    {"siglongjmp", (uintptr_t)b_longjmp_w},
    /* liblog */
    {"__android_log_print", (uintptr_t)b_log_print},
    {"__android_log_write", (uintptr_t)b_log_write},
    {"__android_log_assert", (uintptr_t)b_log_assert},
    {"__android_log_vprint", (uintptr_t)b_log_vprint},
    /* bionic-only libc */
    {"strlcpy", (uintptr_t)b_strlcpy},
    {"strlcat", (uintptr_t)b_strlcat},
    {"__assert2", (uintptr_t)b_assert2},
    {"__system_property_get", (uintptr_t)b_system_property_get},
    {"stat", (uintptr_t)my_stat},
    {"stat64", (uintptr_t)my_stat64},
    {"mkdir", (uintptr_t)u4_mkdir_pub},
    {"unlink", (uintptr_t)u4_unlink_pub},
    {"rename", (uintptr_t)u4_rename_pub},
    {"rmdir", (uintptr_t)u4_rmdir_pub},
    {"lstat64", (uintptr_t)my_lstat64},
    {"fopen64", (uintptr_t)u4_fopen64_pub},
    {"open64", (uintptr_t)u4_open_redirected},
    {"access", (uintptr_t)u4_access},
    {"lstat", (uintptr_t)my_lstat},
    {"fstat", (uintptr_t)my_fstat},
    {"__errno", (uintptr_t)b_errno},
    {"__stack_chk_fail", (uintptr_t)my_stack_chk_fail},
    {"__gnu_Unwind_Find_exidx", (uintptr_t)my_find_exidx},
    /* stdio bridge bionic->glibc (stdio_shim.c) — __sF/_ctype_/_toupper_tab_
     * resolve via dlsym (exported symbols); the functions below need an
     * OVERRIDE (native glibc calls would crash on a FILE* from __sF). */
    {"fwrite", (uintptr_t)b_fwrite},
    {"fopen", (uintptr_t)b_fopen},
    {"fread", (uintptr_t)b_fread},
    {"fputs", (uintptr_t)b_fputs},
    {"fputc", (uintptr_t)b_fputc},
    {"fgetc", (uintptr_t)b_fgetc},
    {"fseek", (uintptr_t)b_fseek},
    {"ftell", (uintptr_t)b_ftell},
    {"fflush", (uintptr_t)b_fflush},
    {"fclose", (uintptr_t)b_fclose},
    {"memcpy", (uintptr_t)my_memcpy},
    {"memmove", (uintptr_t)my_memmove},
    {"__memcpy_chk", (uintptr_t)my_memcpy_chk},
    {"__aeabi_memcpy", (uintptr_t)my_aeabi_memcpy},
    {"__aeabi_memcpy4", (uintptr_t)my_aeabi_memcpy},
    {"__aeabi_memcpy8", (uintptr_t)my_aeabi_memcpy},
    {"__aeabi_memmove", (uintptr_t)my_aeabi_memmove},
    {"__aeabi_memmove4", (uintptr_t)my_aeabi_memmove},
    {"__aeabi_memmove8", (uintptr_t)my_aeabi_memmove},
    {"__aeabi_memset", (uintptr_t)my_aeabi_memset},
    {"__aeabi_memset4", (uintptr_t)my_aeabi_memset},
    {"__aeabi_memset8", (uintptr_t)my_aeabi_memset},
    /* EGL -> egl_shim (GLES2 via SDL2) */
    {"eglGetDisplay", (uintptr_t)egl_shim_GetDisplay},
    {"eglInitialize", (uintptr_t)egl_shim_Initialize},
    {"eglTerminate", (uintptr_t)egl_shim_Terminate},
    {"eglChooseConfig", (uintptr_t)egl_shim_ChooseConfig},
    {"eglCreateWindowSurface", (uintptr_t)egl_shim_CreateWindowSurface},
    {"eglCreatePbufferSurface", (uintptr_t)egl_shim_CreatePbufferSurface},
    {"eglCreateContext", (uintptr_t)egl_shim_CreateContext},
    {"eglDestroyContext", (uintptr_t)egl_shim_DestroyContext},
    {"eglDestroySurface", (uintptr_t)egl_shim_DestroySurface},
    {"eglGetConfigAttrib", (uintptr_t)egl_shim_GetConfigAttrib},
    {"eglGetError", (uintptr_t)egl_shim_GetError},
    {"eglGetProcAddress", (uintptr_t)egl_shim_GetProcAddress},
    {"dlsym", (uintptr_t)my_dlsym_splash}, /* wrap render-thread glViewport */
    {"eglMakeCurrent", (uintptr_t)egl_shim_MakeCurrent},
    {"eglSwapBuffers", (uintptr_t)egl_shim_SwapBuffers},
    {"eglSwapInterval", (uintptr_t)egl_shim_SwapInterval},
    {"eglBindAPI", (uintptr_t)egl_shim_BindAPI},
    {"eglQuerySurface", (uintptr_t)egl_shim_QuerySurface},
    {"eglQueryString", (uintptr_t)egl_shim_QueryString},
    {"eglGetCurrentContext", (uintptr_t)egl_shim_GetCurrentContext},
    {"eglGetCurrentSurface", (uintptr_t)egl_shim_GetCurrentSurface},
    {"eglSurfaceAttrib", (uintptr_t)egl_shim_SurfaceAttrib},
    {"eglReleaseThread", (uintptr_t)egl_releasethread_stub},
    /* ANativeWindow */
    {"ANativeWindow_fromSurface", (uintptr_t)aw_fromSurface},
    {"ANativeWindow_acquire", (uintptr_t)aw_acquire},
    {"ANativeWindow_release", (uintptr_t)aw_release},
    {"ANativeWindow_getWidth", (uintptr_t)aw_getWidth},
    {"ANativeWindow_getHeight", (uintptr_t)aw_getHeight},
    {"ANativeWindow_getFormat", (uintptr_t)aw_getFormat},
    {"ANativeWindow_setBuffersGeometry", (uintptr_t)aw_setBuffersGeometry},
    /* AAsset */
    {"AAssetManager_fromJava", (uintptr_t)aam_fromJava},
    {"AAssetManager_open", (uintptr_t)aam_open},
    {"AAssetManager_openDir", (uintptr_t)aam_openDir},
    {"AAsset_read", (uintptr_t)aa_read},
    {"AAsset_seek", (uintptr_t)aa_seek},
    {"AAsset_seek64", (uintptr_t)aa_seek64},
    {"AAsset_getLength", (uintptr_t)aa_getLength},
    {"AAsset_getLength64", (uintptr_t)aa_getLength},
    {"AAsset_getRemainingLength", (uintptr_t)aa_getRemaining},
    {"AAsset_getRemainingLength64", (uintptr_t)aa_getRemaining},
    {"AAsset_close", (uintptr_t)aa_close},
    {"AAsset_openFileDescriptor", (uintptr_t)aa_openFd},
    {"AAssetDir_getNextFileName", (uintptr_t)aad_getNext},
    {"AAssetDir_close", (uintptr_t)aad_close},
    /* ALooper extras */
    {"ALooper_pollOnce", (uintptr_t)al_pollOnce},
    {"ALooper_forThread", (uintptr_t)al_forThread},
    {"ALooper_acquire", (uintptr_t)al_acquire},
    {"ALooper_release", (uintptr_t)al_release},
    {"ALooper_removeFd", (uintptr_t)al_removeFd},
    {"ALooper_wake", (uintptr_t)al_wake},
    /* AInput extras */
    {"AInputEvent_getDeviceId", (uintptr_t)aie_getDeviceId},
    {"AMotionEvent_getButtonState", (uintptr_t)ame_getButtonState},
    /* OpenSL ES */
    {"slCreateEngine", (uintptr_t)slCreateEngine_shim},
    {"SL_IID_ENGINE", (uintptr_t)&SL_IID_ENGINE_v},
    {"SL_IID_PLAY", (uintptr_t)&SL_IID_PLAY_v},
    {"SL_IID_RECORD", (uintptr_t)&SL_IID_RECORD_v},
    {"SL_IID_VOLUME", (uintptr_t)&SL_IID_VOLUME_v},
    {"SL_IID_BUFFERQUEUE", (uintptr_t)&SL_IID_BUFFERQUEUE_v},
    {"SL_IID_ANDROIDSIMPLEBUFFERQUEUE", (uintptr_t)&SL_IID_ANDROIDSIMPLEBUFFERQUEUE_v},
    {"SL_IID_ANDROIDCONFIGURATION", (uintptr_t)&SL_IID_ANDROIDCONFIGURATION_v},
    /* GL hooks (glClearColor is NOT here -> it resolves through
     * softfp_resolve (sf_glClearColor) because of the float ABI). */
    {"glBindFramebuffer", (uintptr_t)my_glBindFramebuffer},
    {"glCopyTexSubImage2D", (uintptr_t)my_glCopyTexSubImage2D},
    {"glReadPixels", (uintptr_t)my_glReadPixels},
    {"glClear", (uintptr_t)my_glClear},
    {"glDrawElements", (uintptr_t)my_glDrawElements},
    {"glDrawArrays", (uintptr_t)my_glDrawArrays},
    {"glCheckFramebufferStatus", (uintptr_t)my_glCheckFramebufferStatus},
    {"glRenderbufferStorage", (uintptr_t)my_glRenderbufferStorage},
    {"glTexImage2D", (uintptr_t)my_glTexImage2D},
    {"glCompressedTexImage2D", (uintptr_t)my_glCompressedTexImage2D},
    {"glUseProgram", (uintptr_t)my_glUseProgram},
    {"glBindTexture", (uintptr_t)my_glBindTexture},
    {"glActiveTexture", (uintptr_t)my_glActiveTexture},
    {"glEnable", (uintptr_t)my_glEnable},
    {"glDisable", (uintptr_t)my_glDisable},
    {"glColorMask", (uintptr_t)my_glColorMask},
    {"glDepthMask", (uintptr_t)my_glDepthMask},
    {"glDepthFunc", (uintptr_t)my_glDepthFunc},
    {"glCullFace", (uintptr_t)my_glCullFace},
    {"glBlendFunc", (uintptr_t)my_glBlendFunc},
    {"glBlendFuncSeparate", (uintptr_t)my_glBlendFuncSeparate},
    {"glViewport", (uintptr_t)my_glViewport},
    {"glFramebufferTexture2D", (uintptr_t)my_glFramebufferTexture2D},
    {"glFramebufferRenderbuffer", (uintptr_t)my_glFramebufferRenderbuffer},
};
const int u4_framework_overrides_count =
    sizeof(u4_framework_overrides) / sizeof(u4_framework_overrides[0]);
