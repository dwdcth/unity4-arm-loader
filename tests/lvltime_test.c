/* round-304 host test for src/u4_lvltime.c — buildable on macOS and Linux:
 *   cc -D_GNU_SOURCE -O2 -o lvltime_test tests/lvltime_test.c src/u4_lvltime.c -lpthread
 * Usage: lvltime_test <scenario>; assert output with tests/run_tests.sh.
 * The /proc sampler only produces samples on Linux — macOS asserts the
 * graceful-disable path; run the same suite on any Linux box (or the X35S)
 * for sampler coverage. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include "lvltime.h"

static void spin_ms(double ms) { /* busy-wait, burns thread + process CPU */
  struct timespec a;
  clock_gettime(CLOCK_MONOTONIC, &a);
  double t0 = a.tv_sec * 1e3 + a.tv_nsec / 1e6;
  for (;;) {
    clock_gettime(CLOCK_MONOTONIC, &a);
    if (a.tv_sec * 1e3 + a.tv_nsec / 1e6 - t0 >= ms) return;
  }
}

static void sleep_ms(int ms) {
  struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

static void *spin_worker(void *arg) {
  (void)arg;
#if defined(__APPLE__)
  pthread_setname_np("ltspin");
#else
  pthread_setname_np(pthread_self(), "ltspin");
#endif
  spin_ms(600);
  return NULL;
}

int main(int argc, char **argv) {
  const char *sc = argc > 1 ? argv[1] : "all";
  int off = !strcmp(sc, "off");
  int want_sampler = !strcmp(sc, "sampler") || !strcmp(sc, "all");

  if (!off) {
    setenv("U4_LVLTIME", "1", 1);
    setenv("U4_LVLFRAME", "80", 1); /* keep the test fast */
    if (want_sampler) setenv("U4_THRSAMP", "50", 1);
  }
  u4_lvltime_init();
  if (off) {
    /* disabled: every probe below must stay silent (driver asserts this) */
    u4_lvltime_loadlevel_enter("X", 1, 1);
    u4_lvltime_loadlevel_ret("X", 1);
    u4_lvltime_render_begin();
    spin_ms(90); /* above threshold — would log if wrongly enabled */
    u4_lvltime_render_end(9, 99);
    return u4_lvltime_enabled(); /* 0 = pass */
  }
  if (!u4_lvltime_enabled()) { fprintf(stderr, "FAIL: not enabled\n"); return 1; }

  /* scene request bracket */
  u4_lvltime_loadlevel_enter("TestScene", 7, 1);
  spin_ms(30); /* simulates deserialization cost inside the icall */
  u4_lvltime_loadlevel_ret("TestScene", 7);

  /* busy long frame: render > threshold AND frame_thr ~= render */
  u4_lvltime_render_begin();
  spin_ms(120);
  u4_lvltime_render_end(3, 42);

  /* blocked long frame: render > threshold AND frame_thr ~= 0 */
  u4_lvltime_render_begin();
  sleep_ms(120);
  u4_lvltime_render_end(3, 43);

  /* short frame with no level change: must stay silent */
  u4_lvltime_render_begin();
  spin_ms(5);
  u4_lvltime_render_end(3, 44);

  /* short frame WITH level change: must emit the transition line */
  u4_lvltime_render_begin();
  spin_ms(5);
  u4_lvltime_render_end(4, 45);

  /* event right after a busy frame, sleeping only: d_thr must be tiny —
   * if render_end baselined ev_thr at frame START, this enter would inherit
   * the busy frame's spin CPU as phantom d_thr */
  u4_lvltime_render_begin();
  spin_ms(120);
  u4_lvltime_render_end(4, 46);
  sleep_ms(5);
  u4_lvltime_loadlevel_enter("QuietScene", 8, 1);
  sleep_ms(10);
  u4_lvltime_loadlevel_ret("QuietScene", 8);

  if (want_sampler) {
    pthread_t th;
    pthread_create(&th, NULL, spin_worker, NULL);
    pthread_join(th, NULL);
  }
  sleep_ms(150); /* let one more sampler cycle observe the quiet tail */
  u4_lvltime_quit();
  sleep_ms(120); /* sampler must print its stop line within one period */
  return 0;
}
