/*
 * cpuinfo_shim.c -- see cpuinfo_shim.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "cpuinfo_shim.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../config/u4_config.h"

/* Synthetic cpuinfo kept whole-file in memory: 4 CPU blocks are ~2 KiB,
 * exotic many-core boards stay comfortably under this. */
#define CPUINFO_MAX (32 * 1024)
static char g_cpuinfo[CPUINFO_MAX];
static size_t g_cpuinfo_len;
static int g_active;

int u4_cpuinfo_active(void) { return g_active; }

/* ---- pure part (host-testable) ---- */

static int line_is_features(const char *line, size_t len) {
  size_t n = 0;
  while (n < len && (line[n] == ' ' || line[n] == '\t')) n++;
  if (strncmp(line + n, "Features", 8) != 0) return 0;
  n += 8;
  while (n < len && (line[n] == ' ' || line[n] == '\t')) n++;
  return n < len && line[n] == ':';
}

size_t u4_cpuinfo_patch_features(const char *in, size_t in_len, char *out,
                                 size_t out_sz, const char *feature_tokens) {
  if (!in || !out || out_sz == 0) return 0;
  size_t o = 0;
  size_t i = 0;
  while (i < in_len) {
    /* find the end of the current line (keep the terminator) */
    size_t e = i;
    while (e < in_len && in[e] != '\n') e++;
    size_t with_nl = e < in_len ? e + 1 : e;
    int is_features = line_is_features(in + i, e - i);
    if (!is_features) {
      if (o + with_nl - i > out_sz - 1) break;
      memcpy(out + o, in + i, with_nl - i);
      o += with_nl - i;
    } else {
      /* replace everything after "Features" up to (excluding) \n */
      size_t v = i;
      while (v < e && in[v] != ':') v++; /* first ':' on the line */
      if (o + (v - i) + 2 + strlen(feature_tokens) > out_sz - 1) break;
      memcpy(out + o, in + i, v - i + 1); /* "Features" + ':' */
      o += v - i + 1;
      out[o++] = ' ';
      size_t t = strlen(feature_tokens);
      memcpy(out + o, feature_tokens, t);
      o += t;
      if (e < in_len) out[o++] = '\n';
    }
    i = with_nl;
  }
  out[o] = 0;
  return o;
}

/* ---- Linux plumbing ---- */

#ifdef __linux__
#include <sys/auxv.h>
#ifndef HWCAP_NEON
#define HWCAP_NEON (1UL << 12)
#endif

/* ARM32 hwcap bit -> the token name a 32-bit kernel prints in the
 * Features line of /proc/cpuinfo (arch/arm kernel cpuinfo). Bits whose
 * engines have no 32-bit token (swp emulation, java, ...) are skipped
 * on purpose: reporting what the kernel did not grant would be a lie,
 * reporting fewer tokens than set only loses exotic ones no 32-bit
 * parser acts on. */
static const struct { unsigned long bit; const char *tok; } g_hwcap_toks[] = {
    {1UL << 1, "half"},   {1UL << 2, "thumb"},   {1UL << 4, "fastmult"},
    {1UL << 6, "vfp"},    {1UL << 7, "edsp"},    {1UL << 11, "thumbee"},
    {1UL << 12, "neon"},  {1UL << 13, "vfpv3"},  {1UL << 14, "vfpv3d16"},
    {1UL << 15, "tls"},   {1UL << 16, "vfpv4"},  {1UL << 17, "idiva"},
    {1UL << 18, "idivt"}, {1UL << 19, "vfpd32"}, {1UL << 20, "lpae"},
    {1UL << 21, "evtstrm"}, {1UL << 22, "aes"},  {1UL << 23, "pmull"},
    {1UL << 24, "sha1"},  {1UL << 25, "sha2"},   {1UL << 26, "crc32"},
};

static size_t hwcap_tokens(char *buf, size_t sz) {
  unsigned long hw = getauxval(AT_HWCAP);
  size_t o = 0;
  for (size_t k = 0; k < sizeof g_hwcap_toks / sizeof g_hwcap_toks[0]; k++) {
    if (!(hw & g_hwcap_toks[k].bit)) continue;
    size_t t = strlen(g_hwcap_toks[k].tok);
    if (o && o < sz - 1) buf[o++] = ' ';
    if (o + t >= sz - 1) break;
    memcpy(buf + o, g_hwcap_toks[k].tok, t);
    o += t;
  }
  buf[o] = 0;
  return o;
}
#endif /* __linux__ */

int u4_cpuinfo_init(void) {
  g_active = 0;
  g_cpuinfo_len = 0;
  if (!u4_config_bool("perf", "force_neon", 1)) {
    fprintf(stderr, "[cpuinfo] shim off ([perf] force_neon = 0)\n");
    return 0;
  }
#ifdef __linux__
  unsigned long hw = getauxval(AT_HWCAP);
  if (!(hw & HWCAP_NEON)) {
    fprintf(stderr, "[cpuinfo] shim off: host AT_HWCAP reports no NEON "
                    "(would risk SIGILL, serving the real file)\n");
    return 0;
  }
  char tokens[512];
  hwcap_tokens(tokens, sizeof tokens);
#else
  /* host builds never run the guest; keep the linker honest */
  const char *tokens = "neon vfpv3";
#endif
  char real[CPUINFO_MAX];
  FILE *f = fopen("/proc/cpuinfo", "rb");
  if (!f) {
    fprintf(stderr, "[cpuinfo] shim off: cannot read /proc/cpuinfo\n");
    return 0;
  }
  size_t got = fread(real, 1, sizeof real - 1, f);
  fclose(f);
  real[got] = 0;
  g_cpuinfo_len =
      u4_cpuinfo_patch_features(real, got, g_cpuinfo, sizeof g_cpuinfo, tokens);
  if (g_cpuinfo_len == 0) {
    fprintf(stderr, "[cpuinfo] shim off: patch produced no output\n");
    return 0;
  }
  g_active = 1;
#ifdef __linux__
  fprintf(stderr, "[cpuinfo] NEON shim armed: Features -> \"%s\" "
                  "(compat AT_HWCAP=%#lx, %zu bytes)\n",
          tokens, hw, g_cpuinfo_len);
#else
  fprintf(stderr, "[cpuinfo] NEON shim armed (%zu bytes, host build)\n",
          g_cpuinfo_len);
#endif
  return 1;
}

FILE *u4_cpuinfo_fopen(const char *mode) {
  if (!g_active) return NULL;
  /* fmemopen with "r"-family modes over the prepared copy; the engine
   * only ever reads. Pass "rb" through, force read-mode otherwise. */
  const char *m = (mode && (strchr(mode, 'a') || strchr(mode, 'w') ||
                            strchr(mode, '+')))
                      ? "rb"
                      : (mode ? mode : "rb");
  return fmemopen(g_cpuinfo, g_cpuinfo_len, m);
}

int u4_cpuinfo_open(int flags) {
  if (!g_active) return -1;
#ifdef __linux__
  int fd = syscall(SYS_memfd_create, "u4cpuinfo", 0);
  if (fd < 0) return -1;
  if (write(fd, g_cpuinfo, g_cpuinfo_len) != (ssize_t)g_cpuinfo_len) {
    close(fd);
    return -1;
  }
  lseek(fd, 0, SEEK_SET);
  return fd;
#else
  (void)flags;
  return -1;
#endif
}
