/* round-304 host test for src/u4_partsim.c — buildable on macOS and Linux:
 *   cc -D_GNU_SOURCE -O2 -o partsim_test tests/partsim_test.c src/u4_partsim.c
 * Covers: default-off silence, opt-in counting, t accumulation/max, level
 * window flush on switch, and the no-calls edge. Stats are checked by
 * parsing stderr; the driver is tests/partsim_test_run.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "partsim.h"

static void sleep_ms(int ms) {
  struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

static uint32_t fbits(float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  return u;
}

/* one observed call: sleep inside the bracket so dur is measurable */
static void observed(float t, int level, int inside_ms) {
  u4_partsim_begin();
  sleep_ms(inside_ms);
  u4_partsim_end(fbits(t), level);
}

int main(int argc, char **argv) {
  const char *sc = argc > 1 ? argv[1] : "all";

  if (!strcmp(sc, "off")) {
    /* disabled: every entry point must stay silent and uncounted */
    u4_partsim_init();
    if (u4_partsim_enabled()) {
      fprintf(stderr, "FAIL: enabled without env\n");
      return 1;
    }
    observed(60.0f, 3, 120);
    u4_partsim_report("quit");
    if (u4_partsim_enabled()) { /* still off after use */ }
    fprintf(stderr, "off-ok\n");
    return 0;
  }

  setenv("U4_PARTICLE_TRACE", "1", 1);
  u4_partsim_init();
  if (!u4_partsim_enabled()) {
    fprintf(stderr, "FAIL: not enabled\n");
    return 1;
  }

  if (!strcmp(sc, "edges")) {
    /* no calls at all, hooks recorded: report must still print the hook
     * status line (zero calls are only interpretable with it) */
    u4_partsim_hooks(0, 1, 0);
    u4_partsim_report("quit-empty");
    /* level -2 (loadedLevel unavailable) must still count */
    observed(0.5f, -2, 20);
    /* t=0 and subnormal-ish small values must not corrupt stats */
    observed(0.0f, -2, 5);
    u4_partsim_report("quit");
    fprintf(stderr, "edges-done\n");
    return 0;
  }

  /* main scenario: 4 calls of 60s each in lvl 3, then a level switch and
   * one more call in lvl 4 — mirrors the suspected uSequencer pattern;
   * step 3: play/clear counters ride the same windows */
  u4_partsim_hooks(1, 1, 1);
  for (int i = 0; i < 4; i++) observed(60.0f, 3, 30);
  u4_partsim_play_begin(); sleep_ms(15); u4_partsim_play_end(3);
  u4_partsim_clear(3);
  observed(5.0f, 4, 10);
  u4_partsim_clear(4);
  u4_partsim_report("quit");
  fprintf(stderr, "main-done\n");
  return 0;
}
