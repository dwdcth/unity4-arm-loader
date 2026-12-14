/*
 * cpuinfo_shim.h -- virtual /proc/cpuinfo for NEON-blind 32-bit code.
 *
 * Some NEON probes inside the game libraries never touch
 * android_getCpuFeatures(): they fopen("/proc/cpuinfo") and grep
 * strstr("neon") over the first 512 bytes (the NDK r8-era cpufeatures
 * recipe) — embedded DSP/codec probes work this way, and so do
 * Mono/third-party cpuinfo parsers. On an AArch64 kernel the Features
 * line lists 64-bit token names ("fp asimd ..."), so the 32-bit token
 * "neon" never appears and those probes take their no-NEON path even
 * though the CPU (and the kernel's compat view for 32-bit processes)
 * fully supports NEON.
 *
 * The engine's own skinning/vertex NEON dispatch is NOT at stake: it
 * resolves through CPUInfo::Initialize -> android_getCpuFeatures() ->
 * getauxval(AT_HWCAP), which the compat kernel answers correctly —
 * Unity's NEON skinning path is already active without this shim.
 *
 * When enabled, the loader serves a synthetic cpuinfo whose Features
 * lines carry the token names a 32-bit ARM kernel would print, derived
 * honestly from the compat AT_HWCAP bits the kernel granted this
 * process. Everything else in the file is passed through verbatim.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_CPUINFO_SHIM_H
#define U4_CPUINFO_SHIM_H

#include <stddef.h>
#include <stdio.h>

/* Resolve [perf] force_neon (default 1) and probe the host; reads the
 * real /proc/cpuinfo once and prepares the patched copy. Returns 1 when
 * the shim is armed (guest cpuinfo reads will be served from memory),
 * 0 when disabled (config off / host lacks NEON / no /proc). Call once
 * after u4_config_init() and before any guest library loads — the
 * engine's cpuinfo probe runs from its static initializers. */
int u4_cpuinfo_init(void);

/* Cheap check for the open/fopen hooks (no log spam on the hot path). */
int u4_cpuinfo_active(void);

/* Serve the synthetic cpuinfo. mode is the guest's fopen mode ("r"/"rb").
 * Returns NULL when inactive; the caller falls back to the real file. */
FILE *u4_cpuinfo_fopen(const char *mode);

/* open()/open64() flavour: returns a seekable fd over the synthetic
 * contents, or -1 when inactive (caller falls back). */
int u4_cpuinfo_open(int flags);

/* Pure, host-testable: copy `in` to `out` replacing the value of every
 * "Features" line with `feature_tokens`. Lines are processed whole; on
 * a would-be overflow the copy stops after the last complete line that
 * fits. Returns the number of bytes written (excluding the NUL, which
 * is always set when out_sz > 0). */
size_t u4_cpuinfo_patch_features(const char *in, size_t in_len, char *out,
                                 size_t out_sz, const char *feature_tokens);

#endif
