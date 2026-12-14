/*
 * u4_config.c -- see u4_config.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "u4_config.h"

#include <ctype.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>

#define CFG_MAX_FILE (64 * 1024)
#define CFG_MAX_ENTRIES 512

typedef struct {
  char *section; /* lowercased */
  char *key;     /* lowercased */
  char *value;   /* verbatim (trimmed) */
} Entry;

static Entry g_entries[CFG_MAX_ENTRIES];
static int g_n_entries;

static char *xstrdup_lower(const char *s) {
  char *r = strdup(s);
  if (!r) return NULL;
  for (char *p = r; *p; p++) *p = (char)tolower((unsigned char)*p);
  return r;
}

static char *xstrdup_trim(const char *s) {
  while (*s && isspace((unsigned char)*s)) s++;
  const char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1])) end--;
  size_t n = (size_t)(end - s);
  char *r = malloc(n + 1);
  if (!r) return NULL;
  memcpy(r, s, n);
  r[n] = 0;
  return r;
}

static void add_entry(char *section, char *key, char *value) {
  if (g_n_entries >= CFG_MAX_ENTRIES) {
    free(section);
    free(key);
    free(value);
    return;
  }
  g_entries[g_n_entries].section = section;
  g_entries[g_n_entries].key = key;
  g_entries[g_n_entries].value = value;
  g_n_entries++;
}

/* strip a trailing comment starting at an unquoted ';' or '#' */
static void cut_comment(char *line) {
  int quoted = 0;
  for (char *p = line; *p; p++) {
    if (*p == '"') quoted = !quoted;
    else if (!quoted && (*p == ';' || *p == '#')) { *p = 0; return; }
  }
}

int u4_config_init(const char *path) {
  u4_config_free();
  if (!path || !*path) return 0;

  /* accept the game dir (append game.ini), the ini file itself, or any
   * existing regular file (tests use their own names) */
  char file[1024];
  if (snprintf(file, sizeof file, "%s", path) >= (int)sizeof file) return -1;
  struct stat st;
  int is_file = stat(file, &st) == 0 && S_ISREG(st.st_mode);
  if (!is_file) {
    size_t len = strlen(file);
    if (len && file[len - 1] == '/') file[--len] = 0;
    if (snprintf(file + len, sizeof file - len, "/game.ini") >=
        (int)(sizeof file - len))
      return -1;
  }

  FILE *f = fopen(file, "rb");
  if (!f) return 0; /* no config file is fine */

  char *buf = malloc(CFG_MAX_FILE);
  if (!buf) { fclose(f); return -1; }
  size_t got = fread(buf, 1, CFG_MAX_FILE - 1, f);
  fclose(f);
  buf[got] = 0;

  char section[128] = "";
  char *save = NULL;
  int failed = 0;
  for (char *line = strtok_r(buf, "\n", &save); line;
       line = strtok_r(NULL, "\n", &save)) {
    cut_comment(line);
    char *s = line;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) continue;
    if (*s == '[') {
      char *close = strchr(s, ']');
      if (!close) { failed = 1; break; }
      *close = 0;
      char *name = xstrdup_trim(s + 1);
      if (!name) { failed = 1; break; }
      snprintf(section, sizeof section, "%s", name);
      free(name);
      continue;
    }
    char *eq = strchr(s, '=');
    if (!eq) continue; /* tolerate junk lines */
    char *val_start = eq + 1;
    while (eq > s && isspace((unsigned char)eq[-1])) eq--; /* rtrim key */
    *eq = 0;
    char *key_l = xstrdup_lower(s);
    char *val = xstrdup_trim(val_start);
    char *sec_l = xstrdup_lower(section);
    if (!key_l || !val || !sec_l) {
      free(key_l); free(val); free(sec_l);
      failed = 1;
      break;
    }
    add_entry(sec_l, key_l, val);
  }
  free(buf);
  return failed ? -1 : 0;
}

void u4_config_free(void) {
  for (int i = 0; i < g_n_entries; i++) {
    free(g_entries[i].section);
    free(g_entries[i].key);
    free(g_entries[i].value);
  }
  g_n_entries = 0;
}

const char *u4_config_str(const char *section, const char *key,
                          const char *def) {
  /* env override: U4_<SECTION>_<KEY> */
  char env[256];
  if (snprintf(env, sizeof env, "U4_%s_%s", section, key) <
      (int)sizeof env) {
    for (char *p = env; *p; p++)
      *p = (char)toupper((unsigned char)*p);
    const char *v = getenv(env);
    if (v && *v) return v;
  }
  char sec_l[128], key_l[128];
  snprintf(sec_l, sizeof sec_l, "%s", section);
  snprintf(key_l, sizeof key_l, "%s", key);
  for (char *p = sec_l; *p; p++) *p = (char)tolower((unsigned char)*p);
  for (char *p = key_l; *p; p++) *p = (char)tolower((unsigned char)*p);
  for (int i = 0; i < g_n_entries; i++)
    if (strcmp(g_entries[i].section, sec_l) == 0 &&
        strcmp(g_entries[i].key, key_l) == 0)
      return g_entries[i].value;
  return def;
}

int u4_config_bool(const char *section, const char *key, int def) {
  const char *v = u4_config_str(section, key, NULL);
  if (!v || !*v) return def;
  return !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 ||
           strcasecmp(v, "no") == 0 || strcasecmp(v, "off") == 0);
}

long u4_config_int(const char *section, const char *key, long def) {
  const char *v = u4_config_str(section, key, NULL);
  if (!v || !*v) return def;
  char *end = NULL;
  long r = strtol(v, &end, 10);
  if (end == v) return def;
  return r;
}

double u4_config_float(const char *section, const char *key, double def) {
  const char *v = u4_config_str(section, key, NULL);
  if (!v || !*v) return def;
  char *end = NULL;
  double r = strtod(v, &end);
  if (end == v) return def;
  return r;
}

/* Iterate a comma-separated list value into `out` (max entries `cap`,
 * entries trimmed of surrounding whitespace, empty entries skipped).
 * Returns the number of entries written. The returned pointers live in a
 * static buffer valid until the NEXT u4_config_list call — copy anything
 * that must outlive it. */
int u4_config_list(const char *section, const char *key, const char **out,
                   int cap) {
  static char storage[4096];
  const char *v = u4_config_str(section, key, "");
  if (snprintf(storage, sizeof storage, "%s", v) >= (int)sizeof storage)
    return 0;
  int n = 0;
  char *p = storage;
  while (*p && n < cap) {
    while (*p == ',' || isspace((unsigned char)*p)) p++;
    if (!*p) break;
    char *start = p;
    while (*p && *p != ',') p++;
    int had_comma = (*p == ',');
    char *end = p;
    while (end > start && isspace((unsigned char)end[-1])) end--;
    *end = 0;
    if (end > start) out[n++] = start;
    if (!had_comma) break;
    p++; /* step past the (now NUL'd) comma */
  }
  return n;
}
