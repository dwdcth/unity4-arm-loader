/*
 * u4_paths.h -- configurable writable-path isolation ([paths] save_dir).
 *
 * Android games derive their writable locations from Context.getFilesDir
 * () / getExternalFilesDir() and then append game-relative folders. The
 * loader's fake JNI answers those queries; by default it keeps the
 * historical behavior (everything inside the game dir), but when
 * [paths] save_dir is configured every answer points at that directory
 * instead — auto-created at startup — so the game directory (and its
 * read-only SquashFS mount) never receives a write.
 *
 * Precedence: $U4_SAVE_DIR > $U4_PATHS_SAVE_DIR > [paths] save_dir > "".
 * Empty/unset keeps the exact default behavior (no migration needed).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_PATHS_H
#define U4_PATHS_H

/* Resolve (and when configured, mkdir -p) the save dir. Call once after
 * u4_config_init(). Returns 1 when a save dir is configured. */
int u4_paths_init(void);

/* The configured save dir, or "" when unset. Pointer lives forever. */
const char *u4_paths_save_dir(void);

/* Map a path the game wants to WRITE through the save-dir policy:
 *   - paths under the Android app-data prefixes Unity derives from the
 *     fake JNI ( /data/data/<pkg>/... , <save_dir-from-a-previous-run>/... )
 *     land in the save dir;
 *   - when [paths] save_rel names the game's own save folder, relative
 *     paths under it ("./<save_rel>/...", "<save_rel>/...") are moved
 *     into the save dir too.
 * Returns `path` untouched whenever no save dir is configured or the
 * path does not match — the caller must treat the result as const and
 * copy it before the next call on the SAME thread (thread-local
 * rotating buffers, so UnityMain / AsyncReadManager / Mono workers
 * cannot race each other). */
const char *u4_paths_map_writable(const char *path);

/* Create every parent directory of `path` when it lies inside the
 * configured save dir (write modes reach deep paths before any mkdir
 * of their own). No-op without a save dir or for paths outside it. */
void u4_paths_ensure_parents(const char *path);

#endif
