/*
 * cpuinfo_test.c -- Features-line rewrite for the NEON cpuinfo shim
 * (host test; exercises the pure patch function).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <string.h>

#include "cpuinfo_shim.h"

static int failures;

static void check(const char *what, int ok) {
  printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) failures++;
}

/* the exact shape a 32-bit process sees on an AArch64 kernel
 * (measured on a Cortex-A55 handheld: token "neon" absent). */
static const char *AARCH64_CPUINFO =
    "processor\t: 0\n"
    "BogoMIPS\t: 48.00\n"
    "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
    "CPU implementer\t: 0x41\n"
    "CPU architecture: 8\n"
    "CPU variant\t: 0x2\n"
    "CPU part\t: 0xd05\n"
    "CPU revision\t: 0\n"
    "\n"
    "processor\t: 1\n"
    "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
    "CPU implementer\t: 0x41\n"
    "CPU architecture: 8\n"
    "\n"
    "Hardware\t: Rockchip RK3566\n";

int main(void) {
  char out[4096];

  /* 1. both Features lines replaced, everything else identical */
  size_t n = u4_cpuinfo_patch_features(AARCH64_CPUINFO, strlen(AARCH64_CPUINFO),
                                       out, sizeof out,
                                       "half thumb fastmult vfp edsp neon vfpv3");
  char *f1 = strstr(out, "Features\t: half thumb fastmult vfp edsp neon vfpv3");
  int lines = 0;
  for (char *p = out; (p = strstr(p, "neon vfpv3")); p++) lines++;
  check("Features line rewritten", f1 != NULL);
  check("non-Features lines still precede it",
        f1 && f1 > out && strncmp(out, "processor\t: 0\n", 14) == 0);
  check("all Features lines rewritten", lines == 2);
  check("non-Features lines untouched",
        strstr(out, "CPU architecture: 8") && strstr(out, "BogoMIPS\t: 48.00") &&
            strstr(out, "CPU part\t: 0xd05"));
  check("trailing Hardware survives",
        strstr(out, "Hardware\t: Rockchip RK3566\n") != NULL);
  check("output NUL-terminated, sane length",
        n == strlen(out) && n < sizeof out);

  /* 2. the 512-byte cpuinfo-only probe now finds "neon" (the real
   * regression: an embedded DSP/codec probe greps strstr("neon") over
   * the first 512 bytes without consulting AT_HWCAP) */
  char probe[512];
  snprintf(probe, sizeof probe, "%.*s", (int)(n < 511 ? n : 511), out);
  check("engine 512-byte strstr(\"neon\") hits", strstr(probe, "neon") != NULL);

  /* 3. small output buffer: stops on a line boundary, stays terminated */
  char small[80];
  n = u4_cpuinfo_patch_features(AARCH64_CPUINFO, strlen(AARCH64_CPUINFO), small,
                                sizeof small, "neon vfpv3 vfpv4 idiva idivt");
  check("small buffer: no overflow / terminated",
        n < sizeof small && strlen(small) == n && small[n] == 0);
  /* only whole lines are emitted: the char after every \n is the start of
   * a line that fully fit, and no partial Features replacement leaks out */
  check("small buffer: no partial Features line",
        strstr(small, "Features\t: ne") == NULL ||
            strstr(small, "Features\t: neon vfpv3 vfpv4 idiva idivt") != NULL);

  /* 4. no Features line at all -> verbatim copy */
  const char *no_feat = "processor\t: 0\nHardware\t: foo\n";
  n = u4_cpuinfo_patch_features(no_feat, strlen(no_feat), out, sizeof out, "neon");
  check("no Features lines -> verbatim", strcmp(out, no_feat) == 0 && n == strlen(no_feat));

  /* 5. Features line at EOF without trailing newline */
  const char *no_nl = "processor\t: 0\nFeatures\t: fp asimd";
  n = u4_cpuinfo_patch_features(no_nl, strlen(no_nl), out, sizeof out, "neon");
  check("Features without trailing newline", strcmp(out, "processor\t: 0\nFeatures\t: neon") == 0);

  /* 6. indented 'Features' variants are still Features lines */
  const char *spaced = "processor: 0\n  Features : fp\nCPU arch: 8\n";
  n = u4_cpuinfo_patch_features(spaced, strlen(spaced), out, sizeof out, "neon");
  check("space-separated Features matched",
        strcmp(out, "processor: 0\n  Features : neon\nCPU arch: 8\n") == 0);

  /* 7. lines merely containing the word are left alone */
  const char *tricky = "MyFeaturesLine\t: neon-free\nprocessor: 0\n";
  n = u4_cpuinfo_patch_features(tricky, strlen(tricky), out, sizeof out, "neon");
  check("'MyFeaturesLine' untouched", strstr(out, "neon-free") != NULL);

  printf(failures ? "cpuinfo_test: %d FAILURES\n" : "cpuinfo_test: all ok\n",
         failures);
  return failures != 0;
}
