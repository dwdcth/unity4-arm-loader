/*
 * fx_gate_test.c -- per-level effect-gating logic (host test).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fx_gate.h"
#include "u4_config.h"

static int failures;

static void check(const char *what, int got, int want) {
  int ok = got == want;
  printf("%-56s %s (got %d)\n", what, ok ? "ok" : "FAIL", got);
  if (!ok) failures++;
}

static void write_ini(const char *path, const char *body) {
  FILE *f = fopen(path, "w");
  fputs(body, f);
  fclose(f);
}

int main(void) {
  const char *path = "build/fx_gate_test.ini";

  /* 1. defaults: all=1 -> every gameplay level qualifies */
  u4_config_free();
  u4_fx_reset();
  write_ini(path, "");
  u4_config_init(path);
  check("default: menu level 0 not active", u4_fx_gate_active(0), 0);
  check("default: loading level 1 not active", u4_fx_gate_active(1), 0);
  check("default: level 2 active", u4_fx_gate_active(2), 1);
  check("default: level 26 active", u4_fx_gate_active(26), 1);
  check("default: all enabled", u4_fx_all_enabled(), 1);
  check("default: fx enabled", u4_fx_enabled(), 1);

  /* 2. all=0 + legacy per-level gating */
  u4_config_free();
  u4_fx_reset();
  write_ini(path, "[fx]\nall = 0\nlegacy = 1\nlegacy_level = 7\n");
  u4_config_init(path);
  check("legacy: all disabled", u4_fx_all_enabled(), 0);
  check("legacy: fx still enabled", u4_fx_enabled(), 1);
  check("legacy: configured level 7 active", u4_fx_gate_active(7), 1);
  check("legacy: other level 8 inactive", u4_fx_gate_active(8), 0);
  check("legacy: menu level 0 inactive", u4_fx_gate_active(0), 0);

  /* 3. opening_level always-on */
  u4_config_free();
  u4_fx_reset();
  write_ini(path, "[fx]\nall = 0\nopening_level = 26\n");
  u4_config_init(path);
  check("opening: level 26 active", u4_fx_gate_active(26), 1);
  check("opening: level 7 inactive", u4_fx_gate_active(7), 0);

  /* 4. env override */
  u4_config_free();
  u4_fx_reset();
  write_ini(path, "[fx]\nall = 1\n");
  u4_config_init(path);
  setenv("U4_FX_ALL", "0", 1);
  check("env U4_FX_ALL=0 disables all-mode", u4_fx_gate_active(5), 0);
  unsetenv("U4_FX_ALL");
  u4_fx_reset(); /* runtime caches once at boot; tests re-evaluate */
  check("unset env restores all-mode", u4_fx_gate_active(5), 1);

  printf(failures ? "fx_gate_test: %d FAILURES\n" : "fx_gate_test: all ok\n", failures);
  return failures != 0;
}
