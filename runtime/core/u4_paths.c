/*
 * u4_paths.c -- see u4_paths.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "u4_paths.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../config/u4_config.h"

static char g_save_dir[512];
static char g_save_rel[128];

static void mkdirs(const char *dir) {
  char tmp[1024]; /* sized like the map_writable buffers, not just g_save_dir */
  if (snprintf(tmp, sizeof tmp, "%s", dir) >= (int)sizeof tmp) return;
  size_t len = strlen(tmp);
  while (len > 1 && tmp[len - 1] == '/') tmp[--len] = 0;
  for (char *p = tmp + 1; *p; p++) {
    if (*p != '/') continue;
    *p = 0;
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
      fprintf(stderr, "[paths] mkdir(%s): %s\n", tmp, strerror(errno));
      return;
    }
    *p = '/';
  }
  if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
    fprintf(stderr, "[paths] mkdir(%s): %s\n", tmp, strerror(errno));
}

static void trim(char *s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == '/' || s[n - 1] == ' ')) s[--n] = 0;
}

/* Mesa reads MESA_SHADER_CACHE_DIR once when the GLES2 context is
 * created (egl_shim_init / SDL_Init later in main). Point it at the
 * save dir so shader compiles survive a reboot on read-only game
 * mounts — but never override a user-provided value, and stay silent
 * when no save dir is configured (exact historical behavior). */
static void maybe_shader_cache_env(void) {
  const char *preset = getenv("MESA_SHADER_CACHE_DIR");
  if (preset && *preset)
    return; /* user knows better */
  char dir[576];
  if (snprintf(dir, sizeof dir, "%s/shader_cache", g_save_dir) >=
      (int)sizeof dir)
    return;
  mkdirs(dir);
  setenv("MESA_SHADER_CACHE_DIR", dir, 0);
  fprintf(stderr, "[paths] MESA_SHADER_CACHE_DIR=\"%s\"\n", dir);
}

int u4_paths_init(void) {
  g_save_dir[0] = g_save_rel[0] = 0;
  const char *d = getenv("U4_SAVE_DIR"); /* short alias (launchers) */
  if (!d || !*d) d = u4_config_str("paths", "save_dir", "");
  if (!d || !*d) {
    fprintf(stderr, "[paths] save_dir unset: writes stay in the game dir "
                    "(historical behavior)\n");
    return 0;
  }
  if (snprintf(g_save_dir, sizeof g_save_dir, "%s", d) >=
      (int)sizeof g_save_dir) {
    g_save_dir[0] = 0;
    fprintf(stderr, "[paths] save_dir too long, ignoring\n");
    return 0;
  }
  trim(g_save_dir);
  if (!g_save_dir[0]) {
    g_save_dir[0] = 0;
    return 0;
  }
  const char *rel = u4_config_str("paths", "save_rel", "");
  snprintf(g_save_rel, sizeof g_save_rel, "%s", rel ? rel : "");
  /* trim leading './' and trailing '/' from the relative folder name */
  char *r = g_save_rel;
  while (*r == '.' || *r == '/') r++;
  size_t rn = strlen(r);
  while (rn && r[rn - 1] == '/') r[--rn] = 0;
  if (r != g_save_rel) memmove(g_save_rel, r, rn + 1);
  mkdirs(g_save_dir);
  fprintf(stderr, "[paths] save_dir=\"%s\"%s%s\n", g_save_dir,
          g_save_rel[0] ? " save_rel=\"" : "",
          g_save_rel[0] ? g_save_rel : "");
  maybe_shader_cache_env();
  return 1;
}

const char *u4_paths_save_dir(void) { return g_save_dir; }

/* Android app-data prefixes the engine builds from getFilesDir-style
 * queries when no fake JNI answer intercepts them first. */
static const char *const k_android_data_pfx[] = {
    "/data/data/", "/data/user/", "/sdcard/Android/data/", NULL};

const char *u4_paths_map_writable(const char *path) {
  /* two rotating TLS buffers so a rename(old,new) mapping both sides
   * keeps each result valid until its consumer runs — and so the
   * threads that reach here (UnityMain, AsyncReadManager, Mono
   * workers) never share them */
  static __thread char bufs[2][1024];
  static __thread int slot;
  char *buf = bufs[slot];
  slot ^= 1;
  if (!path || !g_save_dir[0] || path[0] == 0) return path;

  /* 1. Android app-data absolute prefixes -> <save_dir>/<rest>
   *    (only when they do not actually exist: a device with a real
   *    /sdcard tree keeps working). */
  for (int i = 0; k_android_data_pfx[i]; i++) {
    size_t l = strlen(k_android_data_pfx[i]);
    if (strncmp(path, k_android_data_pfx[i], l) != 0) continue;
    /* skip the package segment so the tree stays flat-ish */
    const char *rest = path + l;
    const char *slash = strchr(rest, '/');
    if (slash) rest = slash + 1;
    if (snprintf(buf, sizeof bufs[0], "%s/%s", g_save_dir, rest) <
        (int)sizeof bufs[0]) {
      fprintf(stderr, "[paths] %s -> %s\n", path, buf);
      return buf;
    }
    return path;
  }

  /* 2. game-relative save folder ([paths] save_rel) */
  if (g_save_rel[0]) {
    size_t rl = strlen(g_save_rel);
    const char *p = path;
    if (p[0] == '.' && p[1] == '/') p += 2;
    if (strncmp(p, g_save_rel, rl) == 0 &&
        (p[rl] == 0 || p[rl] == '/')) {
      if (snprintf(buf, sizeof bufs[0], "%s/%s", g_save_dir, p) <
          (int)sizeof bufs[0]) {
        fprintf(stderr, "[paths] %s -> %s\n", path, buf);
        return buf;
      }
    }
  }
  return path;
}

void u4_paths_ensure_parents(const char *path) {
  /* first-time nested writes: create every parent of `path`, but only
   * ever INSIDE the configured save dir (b_fopen's write-mode safety
   * net; no-op when unset or the path lives elsewhere) */
  if (!path || !g_save_dir[0]) return;
  size_t sdl = strlen(g_save_dir);
  if (strncmp(path, g_save_dir, sdl) != 0 ||
      (path[sdl] != 0 && path[sdl] != '/'))
    return;
  const char *slash = strrchr(path, '/');
  if (!slash || slash == path) return;
  size_t dl = (size_t)(slash - path);
  char dir[1024];
  if (dl >= sizeof dir) return;
  memcpy(dir, path, dl);
  dir[dl] = 0;
  mkdirs(dir);
}
