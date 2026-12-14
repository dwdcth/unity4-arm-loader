/*
 * fx_gate.c -- per-level gating for the camera post-effect disable pass.
 *
 * Two modes, both driven by game.ini [fx] with env overrides:
 *   all = 1 (default): the disable pass runs on EVERY gameplay level
 *   all = 0:           legacy per-level gating (legacy_level, plus the
 *                      optional extra_level list)
 * keep_effects = 1 beats both (hard off-switch, checked by the caller).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fx_gate.h"
#include "../config/u4_config.h"

static int cached_all = -1;
int u4_fx_all_enabled(void) {
  /* default ON; [fx] all=0 (or U4_FX_ALL=0) is the opt-out */
  if (cached_all < 0)
    cached_all = u4_config_bool("fx", "all", 1);
  return cached_all;
}

/* forget cached answers (host tests re-init the config) */
void u4_fx_reset(void);

static int cached_en = -1;
int u4_fx_enabled(void) {
  if (cached_en < 0) cached_en = u4_fx_all_enabled() || u4_config_bool("fx", "legacy", 0);
  return cached_en;
}

void u4_fx_reset(void) { cached_all = -1; cached_en = -1; }

int u4_fx_legacy_level(void) {
  long v = u4_config_int("fx", "legacy_level", 7);
  if (v < 1 || v > 999) v = 7;
  return (int)v;
}

int u4_fx_gate_active(int level) {
  /* all-scene mode: every gameplay level qualifies */
  if (u4_fx_all_enabled()) return level > 1;
  /* legacy mode: the configured level (plus the always-on opening level
   * when [fx] opening_level is set) */
  if (u4_config_bool("fx", "legacy", 0) && level == u4_fx_legacy_level())
    return 1;
  long opening = u4_config_int("fx", "opening_level", -1);
  return opening > 0 && level == (int)opening;
}
