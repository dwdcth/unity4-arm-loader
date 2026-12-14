/*
 * sym_disk.h -- per-module symbol resolution against on-disk .dynsym.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_SYM_DISK_H
#define U4_SYM_DISK_H

#include <stdint.h>

/* Resolve `symbol` inside the module whose recorded name contains `mod`
 * (e.g. "libmono"). so_load maps only PT_LOAD segments into the arena —
 * the .dynsym section lives in a non-alloc section that never reaches
 * memory — so this parses the ORIGINAL .so file on disk and translates
 * st_value through the module's recorded load base. Returns 0 on miss. */
uintptr_t u4_sym_in_mod(const char *mod, const char *symbol);

/* All live objects of a managed type via Object.FindObjectsOfType(Type),
 * e.g. "UnityEngine.ParticleSystem" or "UnityEngine.MonoBehaviour".
 * Writes up to `cap` object pointers into `out`; returns the count
 * (0 = unavailable, caller should fall back to a scene-tree walk). */
int u4_find_all_of_type(const char *type_name, void **out, int cap);

#endif
