/*
 * paths_test.c -- save-dir resolution + writable-path mapping (host test).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "u4_config.h"
#include "u4_paths.h"

static int failures;

static void check_str(const char *what, const char *got, const char *want) {
  int ok = got && want && strcmp(got, want) == 0;
  printf("%-56s %s (got \"%s\")\n", what, ok ? "ok" : "FAIL",
         got ? got : "(null)");
  if (!ok) failures++;
}

static void write_ini(const char *path, const char *body) {
  FILE *f = fopen(path, "w");
  if (!f) { perror("write_ini"); exit(2); }
  fputs(body, f);
  fclose(f);
}

int main(void) {
  const char *ini = "build/paths_test.ini";
  unsetenv("U4_SAVE_DIR");
  unsetenv("U4_PATHS_SAVE_DIR");

  /* 1. default: nothing configured -> exact historical behavior */
  write_ini(ini, "[paths]\n; save_dir deliberately unset\n");
  u4_config_init(ini);
  check_str("unset: init reports off", u4_paths_init() ? "1" : "0", "0");
  check_str("unset: save_dir empty", u4_paths_save_dir(), "");
  check_str("unset: relative path untouched", u4_paths_map_writable("SaveData/x.sav"), "SaveData/x.sav");
  check_str("unset: android data path untouched", u4_paths_map_writable("/data/data/com.foo/files/a"), "/data/data/com.foo/files/a");

  /* 2. save_dir via INI + save_rel mapping */
  write_ini(ini, "[paths]\nsave_dir = /storage/saves/game\nsave_rel = SaveData\n");
  u4_config_init(ini);
  u4_paths_init();
  check_str("ini: save_dir resolved", u4_paths_save_dir(), "/storage/saves/game");
  check_str("ini: game-relative save folder moves",
            u4_paths_map_writable("./SaveData/x.sav"), "/storage/saves/game/SaveData/x.sav");
  check_str("ini: no ./ prefix also moves",
            u4_paths_map_writable("SaveData/sub/x.sav"), "/storage/saves/game/SaveData/sub/x.sav");
  check_str("ini: other relative paths stay",
            u4_paths_map_writable("assets/x.png"), "assets/x.png");
  check_str("ini: android app-data prefix moves",
            u4_paths_map_writable("/data/data/com.foo/files/fox.sav"),
            "/storage/saves/game/files/fox.sav");
  check_str("ini: non-matching absolute stays",
            u4_paths_map_writable("/etc/passwd"), "/etc/passwd");
  check_str("ini: 'SaveData2' is not the save folder",
            u4_paths_map_writable("SaveData2/x"), "SaveData2/x");

  /* 3. U4_SAVE_DIR alias beats the INI; U4_PATHS_SAVE_DIR beats INI too */
  setenv("U4_SAVE_DIR", "/env/a", 1);
  u4_paths_init();
  check_str("env alias wins", u4_paths_save_dir(), "/env/a");
  unsetenv("U4_SAVE_DIR");
  setenv("U4_PATHS_SAVE_DIR", "/env/b", 1);
  u4_paths_init();
  check_str("U4_PATHS_SAVE_DIR wins over INI", u4_paths_save_dir(), "/env/b");
  /* 4. the short alias outranks the canonical env name */
  setenv("U4_SAVE_DIR", "/env/a", 1);
  u4_paths_init();
  check_str("U4_SAVE_DIR outranks U4_PATHS_SAVE_DIR", u4_paths_save_dir(), "/env/a");
  unsetenv("U4_SAVE_DIR");
  unsetenv("U4_PATHS_SAVE_DIR");

  /* 5. rotating buffers: two mapped paths stay valid simultaneously
   * (rename(old,new) maps both sides before using them) */
  write_ini(ini, "[paths]\nsave_dir = /storage/saves/game\nsave_rel = SaveData\n");
  u4_config_init(ini);
  u4_paths_init();
  const char *a = u4_paths_map_writable("SaveData/a.tmp");
  const char *b = u4_paths_map_writable("SaveData/b.tmp");
  check_str("rotate: first mapping survives the second call", a,
            "/storage/saves/game/SaveData/a.tmp");
  check_str("rotate: second mapping correct", b,
            "/storage/saves/game/SaveData/b.tmp");

  /* 6. trailing slashes trimmed from save_dir */
  setenv("U4_SAVE_DIR", "/slashy/", 1);
  u4_paths_init();
  check_str("trailing slash trimmed", u4_paths_save_dir(), "/slashy");
  check_str("mapping with trimmed dir",
            u4_paths_map_writable("SaveData/x"), "/slashy/SaveData/x");
  unsetenv("U4_SAVE_DIR");

  /* 7. re-init with everything unset returns to pass-through */
  write_ini(ini, "[paths]\n");
  u4_config_init(ini);
  u4_paths_init();
  check_str("re-init: back to unset", u4_paths_save_dir(), "");
  check_str("re-init: mapping passthrough", u4_paths_map_writable("SaveData/x"), "SaveData/x");

  printf(failures ? "paths_test: %d FAILURES\n" : "paths_test: all ok\n",
         failures);
  return failures != 0;
}
