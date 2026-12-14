/* round-304 particle-precompute step 2: opt-in [PARTSIM] observation.
 * Env switch (default OFF, near-zero cost when off):
 *   U4_PARTICLE_TRACE=1
 * Line format (one line per level window + one at teardown, never per call):
 *   [PARTSIM] why=<why> lvl=<L> calls=<N> t_sum=<s>s t_max=<s>s \
 *             dur_sum=<ms>ms dur_max=<ms>ms | total calls=<N> \
 *             t_sum=<s>s dur_sum=<ms>ms dur_max=<ms>ms
 * level=-2 means loadedLevel was unavailable when the call happened.
 * All code runs on UnityMain (the icall thread); nothing here touches
 * Unity APIs — the caller passes the level in. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "partsim.h"

static volatile int g_ps_on;

int u4_partsim_enabled(void) { return g_ps_on; }

static double ps_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static double g_ps_t0;

typedef struct {
  unsigned long calls;
  double t_sum, t_max;   /* simulated seconds passed to Simulate */
  double dur_sum, dur_max; /* wall ms spent inside the icall */
} PsStats;

/* window = calls since the last flush / level change; total = whole run */
static PsStats g_ps_win;
static PsStats g_ps_tot;
static PsStats g_ps_pw, g_ps_pt; /* Internal_Play windows/totals */
static unsigned long g_ps_clr_win, g_ps_clr_tot;
static int g_ps_lvl = -3; /* -3 = no call seen yet */
static int g_ps_hook_sim, g_ps_hook_play, g_ps_hook_clr;

void u4_partsim_begin(void) {
  if (!g_ps_on) return;
  g_ps_t0 = ps_now_ms();
}

static void ps_print(const char *why, const PsStats *w, const PsStats *t) {
  fprintf(stderr,
          "[PARTSIM] why=%s lvl=%d calls=%lu t_sum=%.3fs t_max=%.3fs "
          "dur_sum=%.1fms dur_max=%.1fms | total calls=%lu t_sum=%.3fs "
          "dur_sum=%.1fms dur_max=%.1fms | play=%lu pdur_sum=%.1fms "
          "pdur_max=%.1fms clear=%lu | hooks sim=%d play=%d clear=%d\n",
          why, g_ps_lvl, w->calls, w->t_sum, w->t_max, w->dur_sum,
          w->dur_max, t->calls, t->t_sum, t->dur_sum, t->dur_max,
          g_ps_pw.calls, g_ps_pw.dur_sum, g_ps_pw.dur_max, g_ps_clr_win,
          g_ps_hook_sim, g_ps_hook_play, g_ps_hook_clr);
}

void u4_partsim_hooks(int sim, int play, int clear) {
  g_ps_hook_sim = sim; g_ps_hook_play = play; g_ps_hook_clr = clear;
}

/* shared level-switch handling: flush the window we just left */
static void ps_level_switch(int level) {
  if (level != g_ps_lvl) {
    if (g_ps_lvl != -3 && (g_ps_win.calls > 0 || g_ps_pw.calls > 0 ||
                           g_ps_clr_win > 0))
      ps_print("levelswitch", &g_ps_win, &g_ps_tot);
    memset(&g_ps_win, 0, sizeof g_ps_win);
    memset(&g_ps_pw, 0, sizeof g_ps_pw);
    g_ps_clr_win = 0;
    g_ps_lvl = level;
  }
}

void u4_partsim_end(uint32_t t_bits, int level) {
  if (!g_ps_on) return;
  float t;
  memcpy(&t, &t_bits, 4);
  double dur = ps_now_ms() - g_ps_t0;
  ps_level_switch(level);
  g_ps_win.calls++; g_ps_win.t_sum += t;
  if (t > g_ps_win.t_max) g_ps_win.t_max = t;
  g_ps_win.dur_sum += dur;
  if (dur > g_ps_win.dur_max) g_ps_win.dur_max = dur;
  g_ps_tot.calls++; g_ps_tot.t_sum += t;
  g_ps_tot.dur_sum += dur;
  if (dur > g_ps_tot.dur_max) g_ps_tot.dur_max = dur;
}

static double g_ps_play_t0;

void u4_partsim_play_begin(void) {
  if (!g_ps_on) return;
  g_ps_play_t0 = ps_now_ms();
}

void u4_partsim_play_end(int level) {
  if (!g_ps_on) return;
  double dur = ps_now_ms() - g_ps_play_t0;
  ps_level_switch(level);
  g_ps_pw.calls++; g_ps_pw.dur_sum += dur;
  if (dur > g_ps_pw.dur_max) g_ps_pw.dur_max = dur;
  g_ps_pt.calls++; g_ps_pt.dur_sum += dur;
  if (dur > g_ps_pt.dur_max) g_ps_pt.dur_max = dur;
}

void u4_partsim_clear(int level) {
  if (!g_ps_on) return;
  ps_level_switch(level);
  g_ps_clr_win++; g_ps_clr_tot++;
}

void u4_partsim_report(const char *why) {
  if (!g_ps_on) return;
  if (g_ps_win.calls > 0 || g_ps_pw.calls > 0 || g_ps_clr_win > 0)
    ps_print(why, &g_ps_win, &g_ps_tot);
  else
    /* zero calls: the hook status is the whole point of the line — a
     * sim=0 run says "measurement blind", not "no simulate happened" */
    fprintf(stderr, "[PARTSIM] why=%s lvl=%d nocalls | hooks sim=%d "
            "play=%d clear=%d\n", why, g_ps_lvl, g_ps_hook_sim,
            g_ps_hook_play, g_ps_hook_clr);
  memset(&g_ps_win, 0, sizeof g_ps_win);
  memset(&g_ps_pw, 0, sizeof g_ps_pw);
  g_ps_clr_win = 0;
}

void u4_partsim_init(void) {
  const char *on = getenv("U4_PARTICLE_TRACE");
  if (!on || atoi(on) == 0) return;
  g_ps_on = 1;
  fprintf(stderr,
          "[PARTSIM] on (observing ParticleSystem::Internal_Simulate; "
          "one summary per level window + teardown)\n");
}
