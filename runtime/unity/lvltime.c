/* round-304: opt-in scene-load timing + thread CPU sampler.
 * Env switches (all default OFF, near-zero cost when off):
 *   U4_LVLTIME=1      enable [LVLTIME] event lines
 *   U4_LVLFRAME=<ms>  long-frame threshold for nativeRender (default 100)
 *   U4_THRSAMP=<ms>   [THRSAMP] sampler period, 0/unset = off (e.g. 200)
 * Line formats (t is ms on the shared CLOCK_MONOTONIC):
 *   [LVLTIME] t=..ms dt=..ms d_thr=..ms d_proc=..ms req#N enter lvl="X" idx=I block=B
 *   [LVLTIME] t=..ms dt=..ms d_thr=..ms d_proc=..ms req#N ret lvl="X" idx=I
 *   [LVLTIME] t=..ms frame=F lvl A->B render=..ms frame_thr=..ms frame_proc=..ms
 *   [THRSAMP] t=..ms n_threads=T active=A | tid:comm +ms | ...
 * Each line is emitted with a single write so concurrent logs never interleave.
 *
 * Hints for reading the numbers (indications only — corroborate with
 * [THRSAMP] before drawing conclusions, they are NOT a diagnosis):
 *   frame_thr ~ render wall   suggests UnityMain itself computed
 *   frame_proc >> frame_thr   suggests other threads did work
 *   both ~ 0 vs wall time     suggests waiting, e.g. storage
 * The sampler thread reads /proc only — no Unity API off UnityMain. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <time.h>
#include <pthread.h>
#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include "lvltime.h"

static volatile int g_lt_on;       /* U4_LVLTIME */
static volatile int g_lt_frame_ms = 100;
static volatile int g_lt_samp_ms;  /* U4_THRSAMP, 0 = off */
static atomic_int g_lt_quit;

int u4_lvltime_enabled(void) { return g_lt_on; }

static double u4_lt_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static double u4_lt_cpu_ms(clockid_t ck) {
  struct timespec ts;
  if (clock_gettime(ck, &ts) != 0) return 0.0;
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* --- event path (UnityMain only) --------------------------------------
 * The render thread IS UnityMain and the LoadLevelAsync icall also runs
 * there, so THREAD_CPUTIME_ID below is always UnityMain's own CPU.
 * dt/d_thr/d_proc span since the previous [LVLTIME] line. */
static double ev_t = -1.0, ev_thr, ev_proc;

static void ev_print(const char *fmt, ...) {
  char line[512];
  double t = u4_lt_now_ms();
  double th = u4_lt_cpu_ms(CLOCK_THREAD_CPUTIME_ID);
  double pr = u4_lt_cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
  int n;
  if (ev_t >= 0.0)
    n = snprintf(line, sizeof line,
                 "[LVLTIME] t=%.1fms dt=%.1fms d_thr=%.1fms d_proc=%.1fms ",
                 t, t - ev_t, th - ev_thr, pr - ev_proc);
  else
    n = snprintf(line, sizeof line, "[LVLTIME] t=%.1fms ", t);
  va_list ap;
  va_start(ap, fmt);
  if (n > 0 && n < (int)sizeof line)
    n += vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
  va_end(ap);
  if (n > 0) fprintf(stderr, "%s\n", line);
  else fprintf(stderr, "[LVLTIME] (line overflow)\n");
  ev_t = t; ev_thr = th; ev_proc = pr;
}

static int g_lt_reqno;

void u4_lvltime_loadlevel_enter(const char *scene, int index, int block) {
  if (!g_lt_on) return;
  ++g_lt_reqno;
  ev_print("req#%d enter lvl=\"%s\" idx=%d block=%d", g_lt_reqno,
           scene && scene[0] ? scene : "-", index, block);
}

void u4_lvltime_loadlevel_ret(const char *scene, int index) {
  if (!g_lt_on) return;
  ev_print("req#%d ret lvl=\"%s\" idx=%d", g_lt_reqno,
           scene && scene[0] ? scene : "-", index);
}

/* Per-frame bracket: frame-level CPU deltas are measured from this frame's
 * own begin/end, never from the previous event line. */
static double g_lt_r_t0, g_lt_r_thr0, g_lt_r_proc0;
static int g_lt_last_level = -1; /* -1 = unknown/entry state */

void u4_lvltime_render_begin(void) {
  if (!g_lt_on) return;
  g_lt_r_t0 = u4_lt_now_ms();
  g_lt_r_thr0 = u4_lt_cpu_ms(CLOCK_THREAD_CPUTIME_ID);
  g_lt_r_proc0 = u4_lt_cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
}

void u4_lvltime_render_end(int level, unsigned long frame) {
  if (!g_lt_on) return;
  double dur = u4_lt_now_ms() - g_lt_r_t0;
  double fthr = u4_lt_cpu_ms(CLOCK_THREAD_CPUTIME_ID) - g_lt_r_thr0;
  double fproc = u4_lt_cpu_ms(CLOCK_PROCESS_CPUTIME_ID) - g_lt_r_proc0;
  int changed = level >= 0 && level != g_lt_last_level;
  if (dur < (double)g_lt_frame_ms && !changed) return;
  if (changed) {
    fprintf(stderr,
            "[LVLTIME] t=%.1fms frame=%lu lvl %d->%d render=%.1fms "
            "frame_thr=%.1fms frame_proc=%.1fms\n",
            u4_lt_now_ms(), frame, g_lt_last_level, level, dur, fthr, fproc);
    g_lt_last_level = level;
  } else {
    fprintf(stderr,
            "[LVLTIME] t=%.1fms frame=%lu lvl=%d render=%.1fms "
            "frame_thr=%.1fms frame_proc=%.1fms\n",
            u4_lt_now_ms(), frame, level, dur, fthr, fproc);
  }
  ev_t = u4_lt_now_ms(); /* keep later event deltas off this frame */
  ev_thr = u4_lt_cpu_ms(CLOCK_THREAD_CPUTIME_ID);
  ev_proc = u4_lt_cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
}

/* --- thread sampler (/proc only) -------------------------------------- */
#define LT_MAXT 128
typedef struct {
  int tid;
  char comm[16];
  unsigned long long cpu_ms; /* cumulative utime+stime */
} LtThread;

/* Only the sampler thread touches the history — no lock needed. */
static LtThread g_lt_prev[LT_MAXT];
static int g_lt_prev_n;

/* /proc/<task>/stat: comm is "(...)" and may contain spaces, so anchor on
 * the last ')'; utime/stime are fields 14/15 counted with pid = 1. */
static int lt_parse_stat(const char *path, char *comm, size_t commcap,
                         unsigned long long *cpu_ms) {
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  char buf[512];
  if (!fgets(buf, sizeof buf, f)) { fclose(f); return -1; }
  fclose(f);
  char *rp = strrchr(buf, ')');
  if (!rp || rp[1] != ' ') return -1;
  *rp = 0;
  const char *c = strchr(buf, '(');
  if (c && commcap) {
    size_t i = 0;
    for (++c; *c && i + 1 < commcap; c++)
      comm[i++] = isspace((unsigned char)*c) ? '_' : *c;
    comm[i] = 0;
  }
  char *p = rp + 2; /* first char of field 3 */
  unsigned long long ut = 0, st = 0;
  for (int field = 3; field <= 15 && *p; field++) {
    if (field == 14) ut = strtoull(p, NULL, 10);
    if (field == 15) st = strtoull(p, NULL, 10);
    while (*p && *p != ' ') p++;
    if (*p) p++;
  }
  long hz = sysconf(_SC_CLK_TCK);
  if (hz <= 0) hz = 100;
  *cpu_ms = (ut + st) * 1000ULL / (unsigned long long)hz;
  return 0;
}

static void *lt_sampler(void *unused) {
  (void)unused;
  if (access("/proc/self/task", R_OK) != 0) {
    fprintf(stderr, "[THRSAMP] /proc/self/task unavailable, sampler off\n");
    return NULL;
  }
  fprintf(stderr, "[THRSAMP] start period=%dms\n", g_lt_samp_ms);
  while (!atomic_load(&g_lt_quit)) {
    struct timespec sl = {g_lt_samp_ms / 1000,
                          (long)(g_lt_samp_ms % 1000) * 1000000L};
    while (nanosleep(&sl, &sl) == -1 && errno == EINTR &&
           !atomic_load(&g_lt_quit)) {}
    if (atomic_load(&g_lt_quit)) break;

    LtThread cur[LT_MAXT];
    int n = 0;
    DIR *d = opendir("/proc/self/task");
    if (!d) break;
    struct dirent *de;
    while ((de = readdir(d)) && n < LT_MAXT) {
      if (!isdigit((unsigned char)de->d_name[0])) continue;
      char path[96], comm[16] = "?";
      unsigned long long cpu;
      snprintf(path, sizeof path, "/proc/self/task/%s/stat", de->d_name);
      if (lt_parse_stat(path, comm, sizeof comm, &cpu) != 0) continue;
      cur[n].tid = atoi(de->d_name);
      memcpy(cur[n].comm, comm, sizeof cur[n].comm);
      cur[n].cpu_ms = cpu; /* cumulative; delta computed below */
      n++;
    }
    closedir(d);

    /* deltas vs previous cycle; first cycle yields all-zero deltas */
    typedef struct { int tid; char comm[16]; unsigned long long d; } LtDelta;
    LtDelta act[LT_MAXT];
    int na = 0;
    for (int i = 0; i < n; i++) {
      unsigned long long prev = cur[i].cpu_ms;
      for (int j = 0; j < g_lt_prev_n; j++)
        if (g_lt_prev[j].tid == cur[i].tid) { prev = g_lt_prev[j].cpu_ms; break; }
      if (cur[i].cpu_ms > prev) {
        act[na].tid = cur[i].tid;
        memcpy(act[na].comm, cur[i].comm, sizeof act[na].comm);
        act[na].d = cur[i].cpu_ms - prev;
        na++;
      }
    }
    memcpy(g_lt_prev, cur, sizeof(LtThread) * (size_t)n);
    g_lt_prev_n = n;

    for (int i = 0; i < na; i++) /* selection sort desc, small na */
      for (int j = i + 1; j < na; j++)
        if (act[j].d > act[i].d) { LtDelta t = act[i]; act[i] = act[j]; act[j] = t; }

    char line[1024];
    int len = snprintf(line, sizeof line, "[THRSAMP] t=%.1fms n_threads=%d active=%d",
                       u4_lt_now_ms(), n, na);
    for (int i = 0; i < na && i < 8 && len > 0 && len < (int)sizeof line; i++)
      len += snprintf(line + len, sizeof line - (size_t)len, " | %d:%s +%llums",
                      act[i].tid, act[i].comm, act[i].d);
    fprintf(stderr, "%s\n", line);
  }
  fprintf(stderr, "[THRSAMP] stop\n");
  return NULL;
}

void u4_lvltime_quit(void) { atomic_store(&g_lt_quit, 1); }

void u4_lvltime_init(void) {
  const char *on = getenv("U4_LVLTIME");
  if (!on || atoi(on) == 0) return;
  g_lt_on = 1;
  const char *fr = getenv("U4_LVLFRAME");
  if (fr && atoi(fr) > 0) g_lt_frame_ms = atoi(fr);
  const char *sp = getenv("U4_THRSAMP");
  if (sp && atoi(sp) > 0) g_lt_samp_ms = atoi(sp);
  fprintf(stderr,
          "[LVLTIME] on frame_ms=%d thrsamp=%dms "
          "(hints only: frame_thr~render=thread-local compute, "
          "frame_proc>>frame_thr=other threads, both~0=waiting; "
          "corroborate with [THRSAMP])\n",
          g_lt_frame_ms, g_lt_samp_ms);
  if (!g_lt_samp_ms) return;
  pthread_t th;
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &at, lt_sampler, NULL) != 0)
    fprintf(stderr, "[THRSAMP] pthread_create: %s\n", strerror(errno));
  pthread_attr_destroy(&at);
}
