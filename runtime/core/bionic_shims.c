/*
 * bionic_shims.c -- Bionic libc/C++ runtime + dynamic-linker shims for a
 * Unity 4.x ARM32 Android game running under glibc.
 *
 * Everything here is driven by the actual UNRESOLVED import lists of the
 * loaded game libraries: C++ EABI helpers (cxa guards are 4-byte on ARM32),
 * SHA1, Bionic signal/pthread/sem layouts, sysconf constant translation,
 * and the virtual "/system/lib/*.so" dlopen that hands out a real handle
 * while dlsym resolves against the loader's combined shim tables.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef RTLD_NEXT
#define RTLD_NEXT ((void *)-1L)
#endif
#include <errno.h>
#include <dlfcn.h>
#include <signal.h>
#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <zlib.h>

#include "android_shim.h"
#include "cpuinfo_shim.h"
#include "so_util.h"
#include "u4_paths.h"
#include "util.h"

/* ---------- C++ runtime / ARM EH (bionic) ---------- */

static void u4_cxa_pure_virtual(void) {
  fprintf(stderr, "[shim] __cxa_pure_virtual called (bug in game code)\n");
  abort();
}
static void u4_cxa_call_unexpected(void) {
  fprintf(stderr, "[shim] __cxa_call_unexpected\n");
  abort();
}
/* ARM EH bionic helpers: minimal stubs until exceptions prove needed */
static void *u4_cxa_begin_cleanup(void) { return NULL; }
static void *u4_cxa_type_match(void) { return NULL; }
/* ARM32 C++ EABI §3.2.3 — guard variables are 4-BYTE uint32_t (bit0 =
 * initialized, bit1 = in-progress). A 64-bit implementation reads 8 bytes
 * (skipping construction when neighbors are nonzero) and WRITES 8 bytes,
 * erasing adjacent guards and object pointers. */
static pthread_mutex_t u4_guard_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t u4_guard_cv = PTHREAD_COND_INITIALIZER;
static int u4_cxa_guard_acquire(uint32_t *g) {
  if (__atomic_load_n(g, __ATOMIC_ACQUIRE) & 1u)
    return 0;
  pthread_mutex_lock(&u4_guard_mtx);
  while ((*g & 2u) != 0)
    pthread_cond_wait(&u4_guard_cv, &u4_guard_mtx);
  if (*g & 1u) {
    pthread_mutex_unlock(&u4_guard_mtx);
    return 0;
  }
  *g |= 2u;
  pthread_mutex_unlock(&u4_guard_mtx);
  return 1;
}
static void u4_cxa_guard_release(uint32_t *g) {
  pthread_mutex_lock(&u4_guard_mtx);
  __atomic_store_n(g, 1u, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&u4_guard_cv);
  pthread_mutex_unlock(&u4_guard_mtx);
}
static void u4_cxa_guard_abort(uint32_t *g) {
  pthread_mutex_lock(&u4_guard_mtx);
  __atomic_store_n(g, 0u, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&u4_guard_cv);
  pthread_mutex_unlock(&u4_guard_mtx);
}

static unsigned int u4_page_size = 4096; /* bionic DATA symbol */
static int *u4_get_h_errno(void) { return __h_errno_location(); }

int u4_tkill(int tid, int sig) {
  return (int)syscall(238 /* __NR_tkill, arm32 */, tid, sig);
}

/* std::nothrow object (data) */
static char u4_std_nothrow;

/* ---------- bionic pthread cleanup (cancel handlers) ----------
 * bionic uses explicit functions with a cleanup struct; glibc hides them
 * in macros. Per-thread chain kept so push/pop nest correctly. */
typedef struct u4_cleanup {
  void (*routine)(void *);
  void *arg;
  struct u4_cleanup *prev;
} u4_cleanup;
static __thread u4_cleanup *u4_cleanup_top = NULL;
static void u4_pthread_cleanup_push(u4_cleanup *c, void (*fn)(void *), void *arg) {
  c->routine = fn; c->arg = arg; c->prev = u4_cleanup_top; u4_cleanup_top = c;
}
static void u4_pthread_cleanup_pop(u4_cleanup *c, int execute) {
  if (u4_cleanup_top == c) u4_cleanup_top = c->prev;
  if (execute && c->routine) c->routine(c->arg);
}

/* ---------- ARM EABI div helpers (compiler-rt semantics) ---------- */
extern unsigned __aeabi_uidiv(unsigned a, unsigned b);       /* zig compiler_rt */
extern uint64_t __aeabi_ldivmod_helper(int64_t, int64_t, int64_t *);
static uint64_t u4_gnu_uldivmod_helper(uint64_t a, uint64_t b, uint64_t *rem) {
  *rem = a % b;
  return a / b;
}
static void u4_aeabi_div0(void) {
  fprintf(stderr, "[shim] __aeabi_*div0 (integer divide by zero)\n");
  abort();
}

/* ---------- SHA1 (public-domain style, self-contained) ---------- */
typedef struct { uint32_t s[5]; uint64_t len; uint8_t buf[64]; } u4_sha1;
static void u4_sha1_core(u4_sha1 *c, const uint8_t *p, unsigned n);
static void u4_sha1_transform(uint32_t *s, const uint8_t *b) {
  uint32_t w[80], a, b_, c_, d, e, t; int i;
  for (i = 0; i < 16; i++)
    w[i] = (b[i*4]<<24)|(b[i*4+1]<<16)|(b[i*4+2]<<8)|b[i*4+3];
  for (; i < 80; i++) {
    t = w[i-3]^w[i-8]^w[i-14]^w[i-16];
    w[i] = (t<<1)|(t>>31);
  }
  a=s[0]; b_=s[1]; c_=s[2]; d=s[3]; e=s[4];
  for (i=0;i<80;i++){
    if (i<20) t=((b_&c_)|((~b_)&d))+0x5A827999;
    else if (i<40) t=(b_^c_^d)+0x6ED9EBA1;
    else if (i<60) t=((b_&c_)|(b_&d)|(c_&d))+0x8F1BBCDC;
    else t=(b_^c_^d)+0xCA62C1D6;
    t+=((a<<5)|(a>>27))+e+w[i]; e=d; d=c_; c_=(b_<<30)|(b_>>2); b_=a; a=t;
  }
  s[0]+=a; s[1]+=b_; s[2]+=c_; s[3]+=d; s[4]+=e;
}
static void u4_sha1_core(u4_sha1 *c, const uint8_t *p, unsigned n) {
  while (n) {
    unsigned k = 64 - (c->len % 64);
    if (k > n) k = n;
    memcpy(c->buf + (c->len % 64), p, k);
    c->len += k; p += k; n -= k;
    if (c->len % 64 == 0) u4_sha1_transform(c->s, c->buf);
  }
}
static void SHA1Init(u4_sha1 *c) {
  c->s[0]=0x67452301; c->s[1]=0xEFCDAB89; c->s[2]=0x98BADCFE;
  c->s[3]=0x10325476; c->s[4]=0xC3D2E1F0; c->len=0;
}
static void SHA1Update(u4_sha1 *c, const uint8_t *p, unsigned n) { u4_sha1_core(c, p, n); }
static void SHA1Final(uint8_t *out, u4_sha1 *c) {
  uint64_t bits = c->len * 8;
  uint8_t pad = 0x80; u4_sha1_core(c, &pad, 1);
  pad = 0;
  while (c->len % 64 != 56) u4_sha1_core(c, &pad, 1);
  uint8_t lenb[8]; for (int i=0;i<8;i++) lenb[i] = bits >> (56-8*i);
  u4_sha1_core(c, lenb, 8);
  for (int i=0;i<5;i++){ out[i*4]=c->s[i]>>24; out[i*4+1]=c->s[i]>>16; out[i*4+2]=c->s[i]>>8; out[i*4+3]=c->s[i]; }
}

/* ---------- sensors: none on a handheld ---------- */
static int u4_sensor_zero(void) { return 0; }
static float u4_sensor_f0(void) { return 0.0f; }
static const char *u4_sensor_str(void) { return "none"; }

/* ---------- NDK input extras (history/meta — no history kept) ---------- */
static int u4_motion_history_size(void *e) { (void)e; return 0; }
static float u4_motion_historical_x(void *e, int p, int h) { (void)e;(void)p;(void)h; return 0; }
static float u4_motion_historical_y(void *e, int p, int h) { (void)e;(void)p;(void)h; return 0; }
static int64_t u4_motion_event_time(void *e) { (void)e; return 0; }
static int64_t u4_motion_historical_time(void *e, int p, int h) { (void)e;(void)p;(void)h; return 0; }
static int u4_key_meta_state(void *e) { (void)e; return 0; }
static int32_t u4_motion_button_state(void *e) { (void)e; return 0; }
static int32_t u4_motion_tool_type(void *e, int p) { (void)e;(void)p; return 1; /* TOOL_TYPE_FINGER */ }
static float u4_motion_axis_value(void *e, int32_t axis, int32_t p) {
  FakeInputEvent *fe = (FakeInputEvent *)e;
  (void)p;
  if (fe && axis >= 0 && axis < 32) return fe->axes[axis];
  return 0;
}

/* ---------- Unity 4.x glue callbacks (C++-mangled, called by libmain) ---------- */
/* the glue pulls the input queue itself instead of waiting for the framework */
static void *u4_na_get_input_queue(void) {
  extern struct android_app *g_app_pub(void);
  return g_app_pub()->inputQueue; /* fake AInputQueue */
}
static void u4_na_feed_watchdog(void) {}
static void u4_na_enable_watchdog(int e) { (void)e; }
static void u4_na_first_level_loaded(int l) { (void)l; }
static int u4_na_forward_motion(void *event, void *env) { (void)event; (void)env; return 0; }

/* ---------- real ARM unwinder from device libgcc_s (linked) ----------
 * The ARM EHABI unwinder ABI is identical on bionic/glibc, so the game
 * gets the host libgcc_s implementation directly. */
extern void _Unwind_RaiseException(void);
extern void _Unwind_Resume(void);
extern void _Unwind_DeleteException(void);
extern void _Unwind_GetRegionStart(void);
extern void _Unwind_GetTextRelBase(void);
extern void _Unwind_GetDataRelBase(void);
extern void _Unwind_GetLanguageSpecificData(void);
extern void _Unwind_Complete(void);
extern void _Unwind_Resume_or_Rethrow(void);
extern void _Unwind_VRS_Get(void);
extern void _Unwind_VRS_Set(void);
extern void __gnu_unwind_frame(void);

/* ---------- NDK motion detail getters (Unity 4.x polls all of these) ---------- */
static int64_t u4_motion_downtime(void *e) { (void)e; return 0; }
static int32_t u4_motion_edgeflags(void *e) { (void)e; return 0; }
static int32_t u4_motion_flags(void *e) { (void)e; return 0; }
static int32_t u4_motion_mstate(void *e) { (void)e; return 0; }
static float u4_motion_f1(void *e, int32_t a, int32_t b) { (void)e;(void)a;(void)b; return 1.0f; }
static float u4_motion_pressure(void *e, int32_t p) { (void)e;(void)p; return 1.0f; }
static float u4_motion_size(void *e, int32_t p) { (void)e;(void)p; return 1.0f; }
static float u4_motion_orientation(void *e, int32_t p) { (void)e;(void)p; return 0.0f; }
static float u4_motion_precision(void *e) { (void)e; return 1.0f; }

/* bionic pthread: the registration path on Unity 4.7 stalls on a real
 * monotonic timed-wait; the poll-style answer keeps boot flowing. */
static int u4_cond_timedwait_mono(void *c, void *m, const struct timespec *t) {
  (void)c; (void)m; (void)t;
  return 0;
}

/* the glue thread vanishes via pthread_exit (glibc fallback) mid-boot —
 * log the exit point before dying. */
__attribute__((noreturn)) static void u4_pthread_exit(void *r) {
  fprintf(stderr, "[shim] pthread_exit(%p) from %p\n", r,
          __builtin_return_address(0));
  fflush(stderr);
  pthread_exit(r);
}

/* ---------- filesystem path redirection ----------
 * Three rules, all about keeping a read-only friendly game directory:
 *   1. AOT image override (mono probes "<dll>.so" next to the DLL inside
 *      a possibly READ-ONLY data mount): when a same-named AOT image sits
 *      in the game dir (cwd), serve that instead. Failure falls through
 *      to the original path where mono degrades to JIT — safe either way.
 *   2. Unity probes paths INSIDE the apk ("<apk>/assets/.."); rewrite
 *      them to the unpacked assets/ dir next to the loader.
 *   3. The game may only write INSIDE the game dir: root-level absolute
 *      paths that are not real system prefixes become cwd-relative. */
#include <fcntl.h>
const char *u4_redirect(const char *path, char *buf, size_t bufsz) {
  static int diag_n;
  /* save-dir isolation first: Android app-data prefixes and the
   * configured game-relative save folder move into [paths] save_dir
   * (no-op when unset — bit-for-bit historical behavior). */
  path = u4_paths_map_writable(path);
  const char *aot_env = getenv("U4_AOT_EXTRA");
  if (path && aot_env && strcmp(aot_env, "0") != 0) {
    size_t pl = strlen(path);
    if (pl >= 7 && strcmp(path + pl - 7, ".dll.so") == 0 &&
        strstr(path, "Managed")) {
      const char *base = strrchr(path, '/');
      const char *stem = base ? base + 1 : path;
      if (diag_n++ < 8)
        fprintf(stderr, "[aotdiag] match %s cwd-file=%d\n", stem,
                access(stem, R_OK) == 0);
      if (access(stem, R_OK) == 0) {
        snprintf(buf, bufsz, "./%s", stem);
        return buf;
      }
    }
  }
  /* Unity probes paths inside the apk; the apk name is any *.apk in the
   * path (configurable via [game] apk_name, matched as a name prefix). */
  if (path) {
    const char *slash = strrchr(path, '/');
    /* find "<dir>/<something>.apk/" boundaries anywhere in the path */
    for (const char *p = strstr(path, ".apk/"); p; p = strstr(p + 1, ".apk/")) {
      const char *start = p;
      while (start > path && start[-1] != '/') start--;
      if (start < p) { /* non-empty apk name before ".apk/" */
        snprintf(buf, bufsz, "%s", p + 5 /* len(".apk/") */);
        if (diag_n++ < 8)
          fprintf(stderr, "[redirect] apk-embedded %s -> %s\n", path, buf);
        path = buf;
        break;
      }
    }
    (void)slash;
  }
  static const char *syspfx[] = {
      "/storage", "/proc", "/sys", "/dev", "/tmp", "/etc", "/usr", "/lib",
      "/bin", "/sbin", "/var", "/run", "/mnt", "/opt", "/home", "/root",
      "/media", "/srv", "/boot", "/data", "/sdcard", "/system", NULL};
  if (path && path[0] == '/' && path[1]) {
    /* a path already inside the configured save dir is intentional and
     * must never be re-relativized against the cwd */
    const char *sd = u4_paths_save_dir();
    size_t sdl = sd ? strlen(sd) : 0;
    int under_save = sdl > 0 && strncmp(path, sd, sdl) == 0 &&
                     (path[sdl] == 0 || path[sdl] == '/');
    int is_sys = 0;
    if (!under_save) {
      for (int i = 0; syspfx[i]; i++) {
        size_t l = strlen(syspfx[i]);
        if (strncmp(path, syspfx[i], l) == 0 &&
            (path[l] == 0 || path[l] == '/')) {
          is_sys = 1;
          break;
        }
      }
    }
    if (!is_sys && !under_save) {
      snprintf(buf, bufsz, ".%s", path);
      fprintf(stderr, "[redirect] %s -> %s\n", path, buf);
      return buf;
    }
  }
  return path;
}
int u4_open_redirected(const char *path, int flags) {
  char rb[512];
  if (path && strcmp(path, "/proc/cpuinfo") == 0 && u4_cpuinfo_active()) {
    int cfd = u4_cpuinfo_open(flags);
    if (cfd >= 0) return cfd;
  }
  path = u4_redirect(path, rb, sizeof rb);
  int r = open(path, flags);
  if (path && (strstr(path, ".apk") || strstr(path, "bin/") || strstr(path, "Data") || strstr(path, "obb") || strstr(path, "Managed")))
    fprintf(stderr, "[shim] open(\"%s\") = %d\n", path, r);
  return r;
}
int u4_mkdir(const char *path, int mode) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  /* games often create their save tree one level at a time through
   * mkdir(); under the configured save dir create all parents so a
   * deep first write cannot fail */
  const char *sd = u4_paths_save_dir();
  size_t sdl = sd ? strlen(sd) : 0;
  if (sdl && strncmp(path, sd, sdl) == 0 && path[sdl] == '/') {
    char parents[512];
    if (snprintf(parents, sizeof parents, "%s", path) < (int)sizeof parents) {
      for (char *p = parents + sdl + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(parents, mode);
        *p = '/';
      }
    }
  }
  return mkdir(path, mode);
}
int u4_mkdir_pub(const char *path, int mode) { return u4_mkdir(path, mode); }
int u4_unlink_pub(const char *path) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  return unlink(path);
}
int u4_rename_pub(const char *oldp, const char *newp) {
  char rb1[512], rb2[512];
  oldp = u4_redirect(oldp, rb1, sizeof rb1);
  newp = u4_redirect(newp, rb2, sizeof rb2);
  return rename(oldp, newp);
}
int u4_rmdir_pub(const char *path) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  return rmdir(path);
}
int u4_open64(const char *path, int flags, ...) { return u4_open_redirected(path, flags); }
int u4_access(const char *path, int mode) {
  char rb[512];
  path = u4_redirect(path, rb, sizeof rb);
  return access(path, mode);
}
static FILE *u4_fopen(const char *path, const char *mode) {
  char rb[512];
  if (path && strcmp(path, "/proc/cpuinfo") == 0 && u4_cpuinfo_active()) {
    FILE *cf = u4_cpuinfo_fopen(mode);
    if (cf) return cf;
  }
  path = u4_redirect(path, rb, sizeof rb);
  FILE *f = fopen(path, mode);
  if (path && (strstr(path, ".apk") || strstr(path, "bin/") || strstr(path, "Data") || strstr(path, "obb") || strstr(path, "Managed")))
    fprintf(stderr, "[shim] fopen(\"%s\",%s) = %p\n", path, mode, (void*)f);
  return f;
}
FILE *u4_fopen64_pub(const char *path, const char *mode) {
  return u4_fopen(path, mode);
}

/* ---------- TLS bookkeeping (crash diagnostics) ---------- */
#include <pthread.h>
pthread_key_t u4_keys[64];
int u4_keys_n = 0;
static int u4_key_create(pthread_key_t *k, void (*d)(void *)) {
  int r = pthread_key_create(k, d);
  if (r == 0 && u4_keys_n < 64) u4_keys[u4_keys_n++] = *k;
  return r;
}
static void *u4_getspecific(pthread_key_t k) {
  return pthread_getspecific(k);
}

/* ---------- signal family: forward to the REAL glibc implementation ----------
 * mono/Boehm GC stop-the-world depends on signals actually reaching the
 * target threads, so kill/pthread_kill forward; pthread_cancel with a
 * bionic-style pthread_t would deref garbage in glibc and is denied. */
int u4_pthread_kill(unsigned long th, int sig) {
  static int (*real)(unsigned long, int) = NULL;
  if (!real) real = (int (*)(unsigned long, int))dlsym(RTLD_NEXT, "pthread_kill");
  return real ? real(th, sig) : 0;
}
int u4_kill(int pid, int sig) {
  static int (*real)(int, int) = NULL;
  if (!real) real = (int (*)(int, int))dlsym(RTLD_NEXT, "kill");
  fprintf(stderr, "[shim] kill(pid=%d, sig=%d) fwd\n", pid, sig);
  return real ? real(pid, sig) : 0;
}
int u4_pthread_cancel(unsigned long th) {
  static int (*real)(unsigned long) = NULL;
  if (!real) real = (int (*)(unsigned long))dlsym(RTLD_NEXT, "pthread_cancel");
  fprintf(stderr, "[shim] pthread_cancel(th=%#lx) fwd\n", th);
  return real ? real(th) : 0;
}
int u4_tgkill(int tgid, int tid, int sig) {
  return (int)syscall(268 /* __NR_tgkill, arm32 */, tgid, tid, sig);
}
int u4_kill_other_threads_np(void) {
  /* mono thread teardown calls this; the glibc one tgkill()s every task
   * it can find with bionic-style ids. No-op. */
  fprintf(stderr, "[shim] pthread_kill_other_threads_np -> denied\n");
  return 0;
}

typedef struct {
  void    *handler; /* NOT sa_handler: that name is a glibc macro */
  uint32_t sa_mask;
  uint32_t sa_flags;
  void    *sa_restorer;
} bionic_sigaction_t; /* arm32 bionic: 16 bytes total */

int u4_sigemptyset(uint32_t *set) { if (set) *set = 0; return 0; }
int u4_sigfillset(uint32_t *set) { if (set) *set = ~0u; return 0; }
int u4_sigaddset(uint32_t *set, int sig) {
  if (!set || sig < 1 || sig > 32) return -1;
  *set |= (1u << (sig - 1)); return 0;
}
int u4_sigdelset(uint32_t *set, int sig) {
  if (!set || sig < 1 || sig > 32) return -1;
  *set &= ~(1u << (sig - 1)); return 0;
}
int u4_sigismember(const uint32_t *set, int sig) {
  if (!set || sig < 1 || sig > 32) return -1;
  return (*set & (1u << (sig - 1))) ? 1 : 0;
}
int u4_sigprocmask(int how, const uint32_t *set, uint32_t *oldset) {
  static int (*real)(int, const sigset_t *, sigset_t *) = NULL;
  if (!real) real = (int (*)(int, const sigset_t *, sigset_t *))dlsym(RTLD_NEXT, "sigprocmask");
  sigset_t gs, go;
  if (set) { sigemptyset(&gs); memcpy(&gs, set, 4); }
  int r = real ? real(how, set ? &gs : NULL, oldset ? &go : NULL) : 0;
  if (r == 0 && oldset) memcpy(oldset, &go, 4);
  return r;
}
int u4_pthread_sigmask(int how, const uint32_t *set, uint32_t *oldset) {
  static int (*real)(int, const sigset_t *, sigset_t *) = NULL;
  if (!real) real = (int (*)(int, const sigset_t *, sigset_t *))dlsym(RTLD_NEXT, "pthread_sigmask");
  sigset_t gs, go;
  if (set) { sigemptyset(&gs); memcpy(&gs, set, 4); }
  int r = real ? real(how, set ? &gs : NULL, oldset ? &go : NULL) : 0;
  if (r == 0 && oldset) memcpy(oldset, &go, 4);
  return r;
}
int u4_sigsuspend(const uint32_t *mask) {
  static int (*real)(const sigset_t *) = NULL;
  if (!real) real = (int (*)(const sigset_t *))dlsym(RTLD_NEXT, "sigsuspend");
  sigset_t gm;
  sigemptyset(&gm);
  if (mask) memcpy(&gm, mask, 4);
  return real ? real(&gm) : -1;
}

/* wrap mono's SIGSEGV/SIGILL handlers so the crash scene is dumped
 * (write(2)-safe) before mono's own handler takes over. Hardware faults
 * (si_code>0) MUST reach mono — its JIT implements C#
 * NullReferenceException via SIGSEGV; only software re-raises are
 * intercepted. */
#include <unistd.h>
#include <ucontext.h>
static void (*u4_mono_handlers[65])(int, void *, void *);
static __thread int u4_in_segv = 0;
static void u4_sig_wrapper(int sig, void *si_, void *uc_) {
  siginfo_t *si = (siginfo_t *)si_;
  ucontext_t *uc = (ucontext_t *)uc_;
  uintptr_t pc = uc ? (uintptr_t)uc->uc_mcontext.arm_pc : 0;
  uintptr_t lr = uc ? (uintptr_t)uc->uc_mcontext.arm_lr : 0;
  int code = si ? si->si_code : 0;
  long tid = syscall(224 /* gettid */);
  if (sig == SIGSEGV && (code <= 0 || u4_in_segv >= 2 || !u4_mono_handlers[SIGSEGV]))
    u4_crash_note(sig, code, si ? (uintptr_t)si->si_addr : 0, pc, lr);

  char b[384];
  int n = snprintf(b, sizeof b,
                   "[SIG%d tid=%ld] si_code=%d addr=%p PC=%08lx LR=%08lx "
                   "r0=%08lx r1=%08lx r2=%08lx r3=%08lx r4=%08lx r5=%08lx "
                   "r6=%08lx\n",
                   sig, tid, code, si ? (void *)si->si_addr : NULL,
                   (unsigned long)pc, (unsigned long)lr,
                   uc ? (unsigned long)uc->uc_mcontext.arm_r0 : 0ul,
                   uc ? (unsigned long)uc->uc_mcontext.arm_r1 : 0ul,
                   uc ? (unsigned long)uc->uc_mcontext.arm_r2 : 0ul,
                   uc ? (unsigned long)uc->uc_mcontext.arm_r3 : 0ul,
                   uc ? (unsigned long)uc->uc_mcontext.arm_r4 : 0ul,
                   uc ? (unsigned long)uc->uc_mcontext.arm_r5 : 0ul,
                   uc ? (unsigned long)uc->uc_mcontext.arm_r6 : 0ul);
  if (n > 0) write(2, b, (size_t)n);

  if (pc > 0x10000 && (pc & 3) == 0) {
    write(2, "[SIG-WIDE]", 10);
    const uint32_t *ins = (const uint32_t *)(pc - 64);
    for (int w = 0; w < 20; w++) {
      char wb[24];
      snprintf(wb, sizeof wb, "%s%08x", w == 16 ? ">>" : " ", ins[w]);
      write(2, wb, strlen(wb));
    }
    write(2, "\n", 1);
  }

  { /* mono_pmip translates any JIT address to the C# method name */
    extern void *u4_lookup_mono_pmip(void);
    typedef char *(*pmip_fn)(void *);
    static pmip_fn p_pmip;
    if (!p_pmip) p_pmip = (pmip_fn)u4_lookup_mono_pmip();
    if (p_pmip && pc) {
      char *mname = p_pmip((void *)pc);
      if (mname) {
        int k = snprintf(b, sizeof b, "[MONO-PMIP] PC -> %s\n", mname);
        if (k > 0) write(2, b, (size_t)k);
      }
    }
  }

  if (sig == 11) {
    if (si && (uintptr_t)si->si_addr > 0x1000) {
      extern void u4_dump_map_for(uintptr_t);
      u4_dump_map_for((uintptr_t)si->si_addr);
    }
    if (code <= 0 || u4_in_segv >= 2) {
      extern void u4_scan_stack_text(uintptr_t sp);
      if (uc) u4_scan_stack_text(uc->uc_mcontext.arm_sp);
      _exit(99);
    }
    if (u4_mono_handlers[11]) {
      u4_in_segv++;
      u4_mono_handlers[11](sig, si_, uc_);
      u4_in_segv--;
      return;
    }
    _exit(99);
  }
  if (sig >= 0 && sig < 65 && u4_mono_handlers[sig])
    u4_mono_handlers[sig](sig, si_, uc_);
}
/* bidirectional 16B bionic <-> glibc struct sigaction. The old pointer
 * MUST be converted too — glibc writes 140 bytes into a 16-byte caller
 * stack struct otherwise. */
int u4_sigaction(int sig, const void *act_, void *old_) {
  static int (*real)(int, const struct sigaction *, struct sigaction *) = NULL;
  if (!real) real = (int (*)(int, const struct sigaction *, struct sigaction *))dlsym(RTLD_NEXT, "sigaction");
  if (!real) return 0;
  const bionic_sigaction_t *b = (const bionic_sigaction_t *)act_;
  bionic_sigaction_t *bo = (bionic_sigaction_t *)old_;
  struct sigaction ga, go;
  if (b) {
    memset(&ga, 0, sizeof ga);
    ga.sa_handler = (void (*)(int))b->handler;
    ga.sa_flags = (int)(b->sa_flags & ~0x04000000u /* SA_RESTORER */);
    memcpy(&ga.sa_mask, &b->sa_mask, 4);
    if ((sig == 11 || sig == 4) && b->handler &&
        b->handler != (void *)1) { /* SIG_IGN guard */
      u4_mono_handlers[sig] = (void (*)(int, void *, void *))b->handler;
      ga.sa_handler = u4_sig_wrapper;
    }
  }
  int r = real(sig, b ? &ga : NULL, bo ? &go : NULL);
  if (r == 0 && bo) {
    bo->handler = (void *)go.sa_handler;
    memcpy(&bo->sa_mask, &go.sa_mask, 4);
    bo->sa_flags = (uint32_t)go.sa_flags;
    bo->sa_restorer = NULL;
  }
  fprintf(stderr, "[shim] sigaction(%d) translated both ways\n", sig);
  return r;
}
static int u4_sigaltstack(const void *ss, void *oss) {
  (void)ss; (void)oss;
  return 0;
}

/* ---------- virtual libandroid: libmain/libunity dlopen("/system/lib/...") ----------
 * Unity's glue expects the NDK runtime. We can't give it bionic's
 * libandroid, but our shim tables implement the same surface — so hand
 * out a fake handle and resolve dlsym against the loader's combined
 * tables. The fake handle must be a REAL dlopen handle: Unity passes it
 * to other dl* calls (dlclose/dladdr...) and ld-linux derefs soinfo+0x1a7
 * on a raw fake value. libz stands in; dlsym stays ours. */
static void *g_android_handle = NULL; /* shared with u4_dlclose below */
static void *u4_android_handle(void) {
  if (!g_android_handle) {
    g_android_handle = dlopen("libz.so.1", 2 /*LAZY*/ | 0x100 /*GLOBAL*/);
    if (!g_android_handle) g_android_handle = dlopen("/usr/lib32/libz.so.1", 2);
    fprintf(stderr, "[shim] virtual android handle = %p (libz)\n",
            g_android_handle);
  }
  return g_android_handle;
}
extern DynLibFunction u4_framework_overrides[];
extern const int u4_framework_overrides_count;
extern DynLibFunction u4_bionic_shims[];
extern const int u4_bionic_shims_count;
extern DynLibFunction u4_pthread_table[];
extern const int u4_pthread_count;

/* game library snapshots (registered by unity_main after loading) so that
 * dlopen("libunity.so")+dlsym resolves into our custom-loaded modules */
static DynLibFunction *u4_game_tbl[4];
static int u4_game_tbl_n[4];
void u4_register_game_symbols(int slot, DynLibFunction *tbl, int n) {
  if (slot >= 0 && slot < 4) { u4_game_tbl[slot] = tbl; u4_game_tbl_n[slot] = n; }
}

static void *u4_table_lookup(const char *name) {
  for (int s = 0; s < 4; s++)
    for (int i = 0; i < u4_game_tbl_n[s]; i++)
      if (u4_game_tbl[s] && strcmp(u4_game_tbl[s][i].symbol, name) == 0)
        return (void *)u4_game_tbl[s][i].func;
  for (int i = 0; i < u4_framework_overrides_count; i++)
    if (strcmp(u4_framework_overrides[i].symbol, name) == 0)
      return (void *)u4_framework_overrides[i].func;
  for (int i = 0; i < u4_bionic_shims_count; i++)
    if (strcmp(u4_bionic_shims[i].symbol, name) == 0)
      return (void *)u4_bionic_shims[i].func;
  for (int i = 0; i < u4_pthread_count; i++)
    if (strcmp(u4_pthread_table[i].symbol, name) == 0)
      return (void *)u4_pthread_table[i].func;
  return NULL;
}

static int u4_is_android_lib(const char *name) {
  return name && (strncmp(name, "/system/lib/", 12) == 0 ||
                  strcmp(name, "libandroid.so") == 0 ||
                  strcmp(name, "libc.so") == 0);
}
static int u4_is_game_lib(const char *name) {
  return name && (strcmp(name, "libunity.so") == 0 ||
                  strcmp(name, "unity") == 0 ||
                  strcmp(name, "libmono.so") == 0 ||
                  strcmp(name, "mono") == 0);
}

static void *u4_dlopen(const char *name, int flags) {
  if (u4_is_android_lib(name) || u4_is_game_lib(name)) {
    fprintf(stderr, "[shim] dlopen(\"%s\") -> virtual handle\n", name);
    return u4_android_handle();
  }
  /* Unity Mono puts its optional AOT modules ("<dll>.so") next to the
   * managed DLLs, which may live on a READ-ONLY mount; freshly built AOT
   * images are served from the game dir instead — same basename, cwd.
   * dlopen failure falls back to JIT inside mono, so a bad image is a
   * perf no-op, not a crash. */
  char path[1024];
  size_t len = name ? strlen(name) : 0;
  if (len >= 7 && strcmp(name + len - 7, ".dll.so") == 0) {
    if (getenv("U4_AOT_EXTRA") &&
        strcmp(getenv("U4_AOT_EXTRA"), "0") != 0) {
      const char *base = strrchr(name, '/');
      if (base && base[1] && access(base + 1, R_OK) == 0) {
        snprintf(path, sizeof path, "./%s", base + 1);
        fprintf(stderr, "[aot] serving %s from game dir\n", base + 1);
        name = path;
      }
    }
    name = u4_redirect(name, path, sizeof path);
    flags = RTLD_LAZY | RTLD_LOCAL;
  }
  void *h = dlopen(name, flags);
  if (!h && name && strstr(name, ".dll.so")) {
    const char *err = dlerror();
    fprintf(stderr, "[shim] dlopen(\"%s\", %#x) FAILED: %s\n",
            name ? name : "(null)", flags, err ? err : "?");
  } else {
    fprintf(stderr, "[shim] dlopen(\"%s\", %#x) = %p\n", name ? name : "(null)", flags, h);
  }
  return h;
}
static void *u4_dlsym(void *h, const char *name) {
  void *f = NULL;
  static void *h_android_cache = NULL;
  if (!h_android_cache) h_android_cache = u4_android_handle();
  if (h == h_android_cache) {
    f = u4_table_lookup(name);
    if (!f) f = dlsym(RTLD_DEFAULT, name); /* glibc has getauxval etc. */
  } else {
    f = dlsym(h, name);
  }
  fprintf(stderr, "[shim] dlsym(%p, \"%s\") = %p\n", h, name, f);
  return f;
}

/* libunity's android_cpuInit dlopen("libc.so")s the virtual handle and
 * immediately dlcloses it — a real dlclose would drop libz's refcount
 * (possibly unmapping it) while u4_android_handle() keeps handing the
 * stale pointer out. The virtual handle is process-lifetime by design;
 * real handles (e.g. AOT images from u4_dlopen) close for real. */
static int u4_dlclose(void *h) {
  if (h && h == g_android_handle) {
    fprintf(stderr, "[shim] dlclose(virtual android handle) -> kept\n");
    return 0;
  }
  return dlclose(h);
}

/* ---------- proven Unity-Mono shims ----------
 * 1. syscall(): mono's Android profile signals threads via
 *    syscall(SYS_tgkill) DIRECTLY — bypassing every libc symbol we
 *    intercepted. Guard garbage tids here at the syscall door.
 * 2. sysconf(): bionic _SC constants differ from glibc — sysconf(39) is
 *    NOT _SC_PAGESIZE on glibc, returning garbage that corrupts
 *    mono_pagesize() and breaks init.
 * 3. sem_*: bionic sem_t is 16B, glibc 32B — futex-based reimplementation. */
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <sched.h>

long u4_sysconf(int name) {
  switch (name) {
    case 39: case 40: return getpagesize();
    case 96: return get_nprocs_conf();
    case 97: return get_nprocs();
    case 98: case 99: return 64;
    default: return sysconf(name);
  }
}

long u4_syscall(long n, long a, long b, long c, long d, long e, long f) {
  if (n == SYS_tgkill || n == SYS_tkill) {
    static int logged = 0;
    if (logged++ < 12)
      fprintf(stderr, "[shim] syscall(tgkill tid=%ld sig=%ld) from %p\n",
              (n == SYS_tgkill) ? c : b,
              (n == SYS_tgkill) ? d : c, __builtin_return_address(0));
  }
  return syscall(n, a, b, c, d, e, f);
}

static int u4_futex_op(uint32_t *uaddr, int op, uint32_t val, const struct timespec *to) {
  return (int)syscall(SYS_futex, uaddr, op, val, to, NULL, 0);
}
int u4_sem_init(void *sem, int pshared, unsigned int value) {
  (void)pshared; *(volatile uint32_t *)sem = value; return 0;
}
int u4_sem_destroy(void *sem) { (void)sem; return 0; }
int u4_sem_post(void *sem) {
  volatile uint32_t *c = (volatile uint32_t *)sem;
  __sync_fetch_and_add(c, 1);
  u4_futex_op((uint32_t *)c, 1 /*FUTEX_WAKE*/, 1, NULL);
  return 0;
}
int u4_sem_wait(void *sem) {
  volatile uint32_t *c = (volatile uint32_t *)sem;
  for (;;) {
    uint32_t v = *c;
    if (v > 0) {
      if (__sync_bool_compare_and_swap(c, v, v - 1)) return 0;
      sched_yield();
      continue;
    }
    u4_futex_op((uint32_t *)c, 0 /*FUTEX_WAIT*/, 0, NULL);
  }
}
int u4_sem_trywait(void *sem) {
  volatile uint32_t *c = (volatile uint32_t *)sem;
  uint32_t v = *c;
  if (v > 0 && __sync_bool_compare_and_swap(c, v, v - 1)) return 0;
  errno = EAGAIN; return -1;
}
int u4_sem_getvalue(void *sem, int *out) {
  if (out) *out = *(volatile int *)sem;
  return 0;
}

/* mono declares a BIONIC-layout pthread_attr_t and calls
 * pthread_getattr_np / pthread_attr_getstack — glibc writes its own 64B
 * layout, mono reads bionic offsets => garbage stack bounds => assertion.
 * Bridge: real glibc call on OUR attr, translate fields into bionic layout. */
int u4_pthread_getattr_np(unsigned long th, void *battr) {
  static int (*real)(pthread_t, pthread_attr_t *) = NULL;
  if (!real) real = (int (*)(pthread_t, pthread_attr_t *))dlsym(RTLD_NEXT, "pthread_getattr_np");
  pthread_attr_t ga;
  int r = real ? real((pthread_t)th, &ga) : -1;
  if (r == 0 && battr) {
    void *addr = NULL; size_t sz = 0;
    static int (*gs)(const pthread_attr_t *, void **, size_t *) = NULL;
    if (!gs) gs = (int (*)(const pthread_attr_t *, void **, size_t *))dlsym(RTLD_NEXT, "pthread_attr_getstack");
    if (gs) gs(&ga, &addr, &sz);
    uint32_t *b = (uint32_t *)battr;
    b[0] = 0;
    *(uintptr_t *)&b[1] = (uintptr_t)addr;
    b[2] = (uint32_t)sz;
    b[3] = 4096;
    b[4] = 0;
    b[5] = 0;
    fprintf(stderr, "[shim] getattr_np -> stack %p+%zx\n", addr, sz);
  }
  return r;
}
int u4_pthread_attr_getstack(const void *battr, void **addr, size_t *sz) {
  const uint32_t *b = (const uint32_t *)battr;
  if (addr) *(uintptr_t *)addr = *(const uintptr_t *)&b[1];
  if (sz) *(size_t *)sz = b[2];
  return 0;
}
size_t u4_pthread_attr_getstacksize_b(const void *battr) {
  const uint32_t *b = (const uint32_t *)battr;
  return b[2];
}
void *u4_pthread_attr_getstackaddr_b(const void *battr) {
  const uint32_t *b = (const uint32_t *)battr;
  return *(void *const *)&b[1];
}

/* catch mono's deliberate raise/abort and print the caller + a
 * libmono-text stack scan before the process dies. */
extern void u4_scan_stack_text(uintptr_t sp);
int u4_raise(int sig) {
  fprintf(stderr, "[shim] raise(%d) from %p\n", sig,
          __builtin_return_address(0));
  u4_scan_stack_text((uintptr_t)__builtin_frame_address(0));
  static int (*real)(int) = NULL;
  if (!real) real = (int (*)(int))dlsym(RTLD_NEXT, "raise");
  return real ? real(sig) : 0;
}
void u4_abort(void) {
  fprintf(stderr, "[shim] abort() from %p\n", __builtin_return_address(0));
  u4_scan_stack_text((uintptr_t)__builtin_frame_address(0));
  static void (*real)(void) = NULL;
  if (!real) real = (void (*)(void))dlsym(RTLD_NEXT, "abort");
  if (real) real();
  _exit(98);
}

/* intercept exit() — print code, caller and the mono/unity text stack
 * before dying; the failing subsystem names itself. */
__attribute__((noreturn)) void u4_exit(int code) {
  fprintf(stderr, "[shim] exit(%d) from %p\n", code,
          __builtin_return_address(0));
  u4_scan_stack_text((uintptr_t)__builtin_frame_address(0));
  fflush(stderr);
  _exit(code);
}

/* ---------- the table ---------- */
DynLibFunction u4_bionic_shims[] = {
  {"__cxa_pure_virtual", (uintptr_t)u4_cxa_pure_virtual},
  {"__cxa_call_unexpected", (uintptr_t)u4_cxa_call_unexpected},
  {"__cxa_begin_cleanup", (uintptr_t)u4_cxa_begin_cleanup},
  {"__cxa_type_match", (uintptr_t)u4_cxa_type_match},
  {"__cxa_guard_acquire", (uintptr_t)u4_cxa_guard_acquire},
  {"__cxa_guard_release", (uintptr_t)u4_cxa_guard_release},
  {"__cxa_guard_abort", (uintptr_t)u4_cxa_guard_abort},
  {"__page_size", (uintptr_t)&u4_page_size},
  {"__get_h_errno", (uintptr_t)u4_get_h_errno},
  {"tkill", (uintptr_t)u4_tkill},
  {"_ZSt7nothrow", (uintptr_t)&u4_std_nothrow},
  {"__pthread_cleanup_push", (uintptr_t)u4_pthread_cleanup_push},
  {"__pthread_cleanup_pop", (uintptr_t)u4_pthread_cleanup_pop},
  {"__gnu_uldivmod_helper", (uintptr_t)u4_gnu_uldivmod_helper},
  {"__aeabi_idiv0", (uintptr_t)u4_aeabi_div0},
  {"__aeabi_ldiv0", (uintptr_t)u4_aeabi_div0},
  /* zlib — real device libz */
  {"inflate", (uintptr_t)inflate},
  {"inflateReset", (uintptr_t)inflateReset},
  {"inflateInit_", (uintptr_t)inflateInit_},
  {"inflateInit2_", (uintptr_t)inflateInit2_},
  {"inflateEnd", (uintptr_t)inflateEnd},
  {"deflate", (uintptr_t)deflate},
  {"deflateReset", (uintptr_t)deflateReset},
  {"deflateInit2_", (uintptr_t)deflateInit2_},
  {"deflateEnd", (uintptr_t)deflateEnd},
  {"crc32", (uintptr_t)crc32},
  /* SHA1 */
  {"SHA1Init", (uintptr_t)SHA1Init},
  {"SHA1Update", (uintptr_t)SHA1Update},
  {"SHA1Final", (uintptr_t)SHA1Final},
  /* sensors — stubs */
  {"ASensorManager_getSensorList", (uintptr_t)u4_sensor_zero},
  {"ASensorManager_destroyEventQueue", (uintptr_t)u4_sensor_zero},
  {"ASensorEventQueue_hasEvents", (uintptr_t)u4_sensor_zero},
  {"ASensorEventQueue_getEvents", (uintptr_t)u4_sensor_zero},
  {"ASensorEventQueue_disableSensor", (uintptr_t)u4_sensor_zero},
  {"ASensor_getVendor", (uintptr_t)u4_sensor_str},
  {"ASensor_getType", (uintptr_t)u4_sensor_zero},
  {"ASensor_getResolution", (uintptr_t)u4_sensor_f0},
  {"ASensor_getName", (uintptr_t)u4_sensor_str},
  {"ASensor_getMinDelay", (uintptr_t)u4_sensor_zero},
  /* NDK input extras */
  {"AMotionEvent_getHistorySize", (uintptr_t)u4_motion_history_size},
  {"AMotionEvent_getHistoricalX", (uintptr_t)u4_motion_historical_x},
  {"AMotionEvent_getHistoricalY", (uintptr_t)u4_motion_historical_y},
  {"AMotionEvent_getEventTime", (uintptr_t)u4_motion_event_time},
  {"AMotionEvent_getHistoricalEventTime", (uintptr_t)u4_motion_historical_time},
  {"AKeyEvent_getMetaState", (uintptr_t)u4_key_meta_state},
  {"_MotionEvent_getButtonState", (uintptr_t)u4_motion_button_state},
  {"_MotionEvent_getToolType", (uintptr_t)u4_motion_tool_type},
  {"_MotionEvent_getAxisValue", (uintptr_t)u4_motion_axis_value},
  /* Unity 4.x glue callbacks */
  {"_Z29ANativeActivity_getInputQueuev", (uintptr_t)u4_na_get_input_queue},
  {"_Z28ANativeActivity_feedWatchdogv", (uintptr_t)u4_na_feed_watchdog},
  {"_Z30ANativeActivity_enableWatchdogb", (uintptr_t)u4_na_enable_watchdog},
  {"_Z42ANativeActivity_setFirstLevelHasBeenLoadedb", (uintptr_t)u4_na_first_level_loaded},
  {"_Z42ANativeActivity_forwardMotionEventToDalvikP11AInputEventP7_JNIEnv", (uintptr_t)u4_na_forward_motion},
  /* NDK motion details (batch 2, from the libunity/libmain GOT) */
  {"AMotionEvent_getDownTime", (uintptr_t)u4_motion_downtime},
  {"AMotionEvent_getEdgeFlags", (uintptr_t)u4_motion_edgeflags},
  {"AMotionEvent_getFlags", (uintptr_t)u4_motion_flags},
  {"AMotionEvent_getMetaState", (uintptr_t)u4_motion_mstate},
  {"AMotionEvent_getHistoricalPressure", (uintptr_t)u4_motion_f1},
  {"AMotionEvent_getHistoricalSize", (uintptr_t)u4_motion_f1},
  {"AMotionEvent_getPressure", (uintptr_t)u4_motion_pressure},
  {"AMotionEvent_getSize", (uintptr_t)u4_motion_size},
  {"AMotionEvent_getOrientation", (uintptr_t)u4_motion_orientation},
  {"AMotionEvent_getToolMajor", (uintptr_t)u4_motion_f1},
  {"AMotionEvent_getToolMinor", (uintptr_t)u4_motion_f1},
  {"AMotionEvent_getTouchMajor", (uintptr_t)u4_motion_f1},
  {"AMotionEvent_getTouchMinor", (uintptr_t)u4_motion_f1},
  {"AMotionEvent_getXPrecision", (uintptr_t)u4_motion_precision},
  {"AMotionEvent_getYPrecision", (uintptr_t)u4_motion_precision},
  {"pthread_cond_timedwait_monotonic_np", (uintptr_t)u4_cond_timedwait_mono},
  {"sigaction", (uintptr_t)u4_sigaction},
  {"raise", (uintptr_t)u4_raise},
  {"pthread_getattr_np", (uintptr_t)u4_pthread_getattr_np},
  {"pthread_attr_getstack", (uintptr_t)u4_pthread_attr_getstack},
  {"pthread_attr_getstacksize", (uintptr_t)u4_pthread_attr_getstacksize_b},
  {"pthread_attr_getstackaddr", (uintptr_t)u4_pthread_attr_getstackaddr_b},
  {"abort", (uintptr_t)u4_abort},
  {"sigemptyset", (uintptr_t)u4_sigemptyset},
  {"sigfillset", (uintptr_t)u4_sigfillset},
  {"sigaddset", (uintptr_t)u4_sigaddset},
  {"sigdelset", (uintptr_t)u4_sigdelset},
  {"sigismember", (uintptr_t)u4_sigismember},
  {"sigprocmask", (uintptr_t)u4_sigprocmask},
  {"pthread_sigmask", (uintptr_t)u4_pthread_sigmask},
  {"sigsuspend", (uintptr_t)u4_sigsuspend},
  {"sysconf", (uintptr_t)u4_sysconf},
  {"syscall", (uintptr_t)u4_syscall},
  {"sem_init", (uintptr_t)u4_sem_init},
  {"sem_destroy", (uintptr_t)u4_sem_destroy},
  {"sem_post", (uintptr_t)u4_sem_post},
  {"sem_wait", (uintptr_t)u4_sem_wait},
  {"sem_trywait", (uintptr_t)u4_sem_trywait},
  {"sem_getvalue", (uintptr_t)u4_sem_getvalue},
  {"dlopen", (uintptr_t)u4_dlopen},
  {"dlsym", (uintptr_t)u4_dlsym},
  {"dlclose", (uintptr_t)u4_dlclose},
  {"pthread_exit", (uintptr_t)u4_pthread_exit},
  {"pthread_kill", (uintptr_t)u4_pthread_kill},
  {"pthread_cancel", (uintptr_t)u4_pthread_cancel},
  {"tgkill", (uintptr_t)u4_tgkill},
  {"pthread_kill_other_threads_np", (uintptr_t)u4_kill_other_threads_np},
  {"kill", (uintptr_t)u4_kill},
  {"pthread_key_create", (uintptr_t)u4_key_create},
  {"pthread_getspecific", (uintptr_t)u4_getspecific},
  {"open", (uintptr_t)u4_open_redirected},
  {"open64", (uintptr_t)u4_open64},
  {"mkdir", (uintptr_t)u4_mkdir},
  {"access", (uintptr_t)u4_access},
  {"exit", (uintptr_t)u4_exit},
  {"fopen", (uintptr_t)u4_fopen},
  {"fopen64", (uintptr_t)u4_fopen},
  {"_Unwind_RaiseException", (uintptr_t)&_Unwind_RaiseException},
  {"_Unwind_Resume", (uintptr_t)&_Unwind_Resume},
  {"_Unwind_DeleteException", (uintptr_t)&_Unwind_DeleteException},
  {"_Unwind_GetRegionStart", (uintptr_t)&_Unwind_GetRegionStart},
  {"_Unwind_GetTextRelBase", (uintptr_t)&_Unwind_GetTextRelBase},
  {"_Unwind_GetDataRelBase", (uintptr_t)&_Unwind_GetDataRelBase},
  {"_Unwind_GetLanguageSpecificData", (uintptr_t)&_Unwind_GetLanguageSpecificData},
  {"_Unwind_Complete", (uintptr_t)&_Unwind_Complete},
  {"_Unwind_Resume_or_Rethrow", (uintptr_t)&_Unwind_Resume_or_Rethrow},
  {"_Unwind_VRS_Get", (uintptr_t)&_Unwind_VRS_Get},
  {"_Unwind_VRS_Set", (uintptr_t)&_Unwind_VRS_Set},
  {"__gnu_unwind_frame", (uintptr_t)&__gnu_unwind_frame},
  {"sigaltstack", (uintptr_t)u4_sigaltstack},
};
const int u4_bionic_shims_count =
    sizeof(u4_bionic_shims) / sizeof(u4_bionic_shims[0]);
