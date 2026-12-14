/*
 * collider_cache.h -- persistent PhysX collision-mesh cook cache.
 *
 * Unity 4 cooks every NxTriangleMesh / NxConvexMesh descriptor through
 * NxCookTriangleMesh / NxCookConvexMesh on EVERY scene enter (2+ s of
 * pure CPU on level 26 of the reference game, far more on big town
 * scenes). The cooked bytes are a pure function of the descriptor, so
 * u4_collider_cache_install() pattern-scans libunity's .text for the
 * two cook call sites inside CookCollisionMesh (zero hardcoded
 * offsets; any other Unity 4.x build simply logs "pattern not found")
 * and rebinds them to wrappers that serve the cooked stream from a
 * RAM LRU + disk cache keyed by a 128-bit content hash.
 *
 * Call install() once right after libunity has been loaded (while
 * text_base/text_size still point at it) and report() at shutdown.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_COLLIDER_CACHE_H
#define U4_COLLIDER_CACHE_H

/* Scan libunity's .text (current text_base/text_size from so_util)
 * and hook the cook call sites. Returns 1 when the cache is armed. */
int u4_collider_cache_install(void);

/* Print the compact telemetry summary (also emitted every N lookups). */
void u4_collider_cache_report(void);

#endif
