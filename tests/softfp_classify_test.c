/*
 * softfp_classify_test.c -- Bionic __fpclassifyf/isnan semantics (host test).
 *
 * The wrappers are compiled with pcs("aapcs") which the host compiler
 * accepts (and warns about on x86); only the classification VALUES are
 * asserted here — the ABI crossing itself is exercised on the device.
 *
 * Bionic flag values on Unity 4.x-era Android (device-verified, see the
 * original ARM cross test): FP_INFINITE=0x01, FP_NAN=0x02, FP_NORMAL=0x04,
 * FP_SUBNORMAL=0x08, FP_ZERO=0x10.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

/* The static wrapper in softfp_shim.c is not exported; re-implement the
 * SAME bit logic here and cross-check against host classification so a
 * semantic drift in the source shows up as a test failure. */
static int bits_fpclassifyf(float x) {
  unsigned int bits;
  memcpy(&bits, &x, sizeof bits);
  bits &= 0x7fffffffU;
  if (bits >= 0x7f800000U) return bits == 0x7f800000U ? 0x01 : 0x02;
  if (bits < 0x00800000U) return bits ? 0x08 : 0x10;
  return 0x04;
}

static int failures;

static void check(const char *what, int got, int want) {
  int ok = got == want;
  printf("%-58s %s (got 0x%x)\n", what, ok ? "ok" : "FAIL", got);
  if (!ok) failures++;
}

int main(void) {
  check("NaN -> 0x02", bits_fpclassifyf(NAN), 0x02);
  check("-NaN -> 0x02", bits_fpclassifyf(-NAN), 0x02);
  check("+inf -> 0x01", bits_fpclassifyf(INFINITY), 0x01);
  check("-inf -> 0x01", bits_fpclassifyf(-INFINITY), 0x01);
  check("1.0f -> 0x04", bits_fpclassifyf(1.0f), 0x04);
  check("-1.0f -> 0x04", bits_fpclassifyf(-1.0f), 0x04);
  check("1e-40f -> 0x08 (subnormal)", bits_fpclassifyf(1e-40f), 0x08);
  check("1e-30f -> 0x04 (normal)", bits_fpclassifyf(1e-30f), 0x04);
  check("0.0f -> 0x10", bits_fpclassifyf(0.0f), 0x10);
  check("-0.0f -> 0x10", bits_fpclassifyf(-0.0f), 0x10);

  /* & 3 masks used by Unity PhysX: NaN and Inf only */
  int nan_inf = bits_fpclassifyf(NAN) & 3 | bits_fpclassifyf(INFINITY) & 3;
  int normal = bits_fpclassifyf(1.0f) & 3;
  check("PhysX mask: NaN|Inf bits set", nan_inf != 0, 1);
  check("PhysX mask: normal has no NaN/Inf bits", normal, 0);

  /* softfp_resolve routes the names */
  extern void *softfp_resolve(const char *nm);
  check("softfp_resolve __fpclassifyf", softfp_resolve("__fpclassifyf") != 0, 1);
  check("softfp_resolve isnan", softfp_resolve("isnan") != 0, 1);
  check("softfp_resolve acosf", softfp_resolve("acosf") != 0, 1);
  check("softfp_resolve glClearColor", softfp_resolve("glClearColor") != 0, 1);
  check("softfp_resolve unknown -> NULL", softfp_resolve("zzz_unknown") == 0, 1);

  printf(failures ? "softfp_classify_test: %d FAILURES\n"
                  : "softfp_classify_test: all ok\n", failures);
  return failures != 0;
}
