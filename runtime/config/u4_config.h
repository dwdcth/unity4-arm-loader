/*
 * u4_config.h -- zero-dependency INI configuration with env overrides.
 *
 * The loader reads `<game dir>/game.ini` once at startup (u4_config_init).
 * Lookup precedence: environment variable first, then the INI file, then
 * the caller-supplied default:
 *
 *   u4_config_str("fx", "disable_components", ""):
 *     1. $U4_FX_DISABLE_COMPONENTS   (any non-empty value wins)
 *     2. [fx] disable_components = ...
 *     3. ""
 *
 * Bool/int/float getters parse the resolved string. Keys and sections are
 * case-insensitive; the parser tolerates `;`/`#` comments, whitespace and
 * CRLF line endings. Files are capped at 64 KiB / 512 entries.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_CONFIG_H
#define U4_CONFIG_H

/* Load game.ini from `path` (pass the game dir or the file itself).
 * Missing file is not an error — lookups fall back to env + default.
 * Returns 0 on success (including "no file"), -1 on I/O/parse failure. */
int u4_config_init(const char *path);

/* Release all memory (values are heap-copied strings). */
void u4_config_free(void);

/* Raw lookup. Returns def when neither env nor INI provides a value. */
const char *u4_config_str(const char *section, const char *key,
                          const char *def);

/* Typed getters over u4_config_str(). */
int u4_config_bool(const char *section, const char *key, int def);
long u4_config_int(const char *section, const char *key, long def);
double u4_config_float(const char *section, const char *key, double def);

/* Iterate a comma-separated list value into `out` (max entries `cap`,
 * entries trimmed of surrounding whitespace, empty entries skipped).
 * Returns the number of entries written. */
int u4_config_list(const char *section, const char *key, const char **out,
                   int cap);

#endif
