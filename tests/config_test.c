/*
 * config_test.c -- INI parsing + env override precedence (host test).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "u4_config.h"

static int failures;

static void check_str(const char *what, const char *got, const char *want) {
  int ok = got && want && strcmp(got, want) == 0;
  printf("%-52s %s (got \"%s\")\n", what, ok ? "ok" : "FAIL",
         got ? got : "(null)");
  if (!ok) failures++;
}

static void check_long(const char *what, long got, long want) {
  int ok = got == want;
  printf("%-52s %s (got %ld)\n", what, ok ? "ok" : "FAIL", got);
  if (!ok) failures++;
}

static void write_ini(const char *path, const char *body) {
  FILE *f = fopen(path, "w");
  if (!f) { perror("write_ini"); exit(2); }
  fputs(body, f);
  fclose(f);
}

int main(void) {
  const char *path = "build/config_test.ini";

  /* 1. basic sections / keys / trimming / comments */
  write_ini(path,
            "; comment\n"
            "# also comment\n"
            "[game]\n"
            "package = com.example.game \n"
            "obb_version=12\n"
            "skip_oncreate = 1\n"
            "[ fx ]\n"
            "disable_components = A, B,C\n"
            "[timing]\n"
            "fixed_dt = 0.04 ; trailing comment\n");
  if (u4_config_init(path) != 0) { printf("FAIL: parse returned -1\n"); return 1; }
  check_str("section+key lookup", u4_config_str("game", "package", "d"), "com.example.game");
  check_str("no-space assignment", u4_config_str("GAME", "OBB_VERSION", "d"), "12");
  check_str("value trimming", u4_config_str("fx", "disable_components", "d"), "A, B,C");
  check_str("missing key -> default", u4_config_str("fx", "nope", "fallback"), "fallback");
  check_long("int getter", u4_config_int("game", "obb_version", -1), 12);
  {
    double v = u4_config_float("timing", "fixed_dt", 0.0);
    int ok = v > 0.0399 && v < 0.0401;
    printf("%-52s %s (got %.4f)\n", "float getter", ok ? "ok" : "FAIL", v);
    if (!ok) failures++;
  }
  {
    const char *list[8];
    int n = u4_config_list("fx", "disable_components", list, 8);
    int ok = n == 3 && !strcmp(list[0], "A") && !strcmp(list[1], "B") &&
             !strcmp(list[2], "C");
    printf("%-52s %s (n=%d)\n", "list getter (trim + split)", ok ? "ok" : "FAIL", n);
    if (!ok) failures++;
  }

  /* 2. env beats INI */
  setenv("U4_TIMING_FIXED_DT", "0.02", 1);
  {
    double v = u4_config_float("timing", "fixed_dt", 0.0);
    int ok = v > 0.0199 && v < 0.0201;
    printf("%-52s %s (got %.4f)\n", "env override wins over INI", ok ? "ok" : "FAIL", v);
    if (!ok) failures++;
  }
  unsetenv("U4_TIMING_FIXED_DT");
  check_str("unset env falls back to INI", u4_config_str("timing", "fixed_dt", "d"), "0.04");

  /* 3. empty env does NOT override */
  setenv("U4_GAME_PACKAGE", "", 1);
  check_str("empty env ignored", u4_config_str("game", "package", "d"), "com.example.game");
  unsetenv("U4_GAME_PACKAGE");

  /* 4. bool semantics */
  check_long("bool default when key missing", u4_config_bool("fx", "nothing", 1), 1);
  check_long("bool INI skip_oncreate = 1", u4_config_bool("game", "skip_oncreate", 0), 1);
  setenv("U4_GAME_SKIP_ONCREATE", "0", 1);
  check_long("bool env U4_GAME_SKIP_ONCREATE=0", u4_config_bool("game", "skip_oncreate", 1), 0);
  unsetenv("U4_GAME_SKIP_ONCREATE");
  setenv("U4_FX_ALL", "0", 1);
  check_long("bool 0 -> false", u4_config_bool("fx", "all", 1), 0);
  setenv("U4_FX_ALL", "false", 1);
  check_long("bool false -> false", u4_config_bool("fx", "all", 1), 0);

  /* 5. missing file is fine */
  u4_config_free();
  unsetenv("U4_FX_ALL");
  if (u4_config_init("/nonexistent/dir") != 0) { printf("FAIL: missing file\n"); failures++; }
  else printf("%-52s ok\n", "missing file not an error");
  check_str("lookup after missing file", u4_config_str("a", "b", "zz"), "zz");

  /* 6. accepting a directory (appends game.ini) */
  write_ini("build/config_test_dir.ini", "[x]\ny = z\n");
  u4_config_free();
  u4_config_init("build"); /* no game.ini here -> defaults, no crash */
  check_str("directory without game.ini", u4_config_str("x", "y", "zz"), "zz");

  printf(failures ? "config_test: %d FAILURES\n" : "config_test: all ok\n", failures);
  return failures != 0;
}
