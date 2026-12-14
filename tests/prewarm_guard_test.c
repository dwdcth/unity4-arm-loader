/*
 * prewarm_guard_test.c -- host tests for the Shuriken prewarm guard:
 * the ARM pattern matcher (synthetic PIC instruction buffers shaped
 * like the verified libunity sequence), the roData sanity gate, and
 * the bypass wrapper's observable contract (flag cleared + dt forced
 * to 0 + *out_t zeroed ONLY for the exact Play()-prewarm signature;
 * everything else — skip off, dt != 0, non-prewarm — restored or
 * untouched on return).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "prewarm_guard.h"

/* so_util globals the implementation references; stubbed for host. */
void *text_base, *data_base;
size_t text_size, data_size;

#include "prewarm_guard.c"

static int failures;

static void check(const char *what, int ok) {
  printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok)
    failures++;
}

/* ---------- encoding helpers ---------- */

static uint32_t ldr_pc(uint32_t at, uint32_t target, uint32_t rd) {
  return 0xe59f0000u | (rd << 12) | (target - at - 8);
}
static uint32_t add_pc(uint32_t rd, uint32_t rm) {
  return 0xe08f0000u | (rd << 12) | rm;
}
static uint32_t bl_to(uint32_t from, uint32_t to) {
  int64_t d = (int64_t)to - from - 8;
  return 0xeb000000u | (uint32_t)((d >> 2) & 0xffffffu);
}

/* ---------- synthetic image ----------
 * Shaped like the verified libunity sequence: prologue -> caller bl ->
 * GOT-org ldr ... GOTOFF ldr -> add rX,pc,rX, literal pool, needle in
 * the pool region (the "rodata"). All offsets relative, none of them
 * from a specific build. */
enum {
  T_N = 0x800,       /* words */
  T_FN = 0x80,       /* prologue */
  T_BL = 0x200,      /* the single call site */
  T_GOTLDR = 0x2a4,  /* ldr r3 -> GOT-org literal */
  T_MIDLDR = 0x2b8,  /* ldr r1 (another GOTOFF string) */
  T_SLDR = 0x2bc,    /* ldr r2 -> needle GOTOFF literal */
  T_ADD = 0x2c0,     /* add r3, pc, r3 */
  T_LITGOT = 0x334,
  T_LITMID = 0x330,
  T_LITSTR = 0x338,
  T_STR = 0x400,     /* needle bytes */
  T_GOT = 0x2000,    /* virtual GOT org */
};

static void build_image(uint32_t *w) {
  memset(w, 0, T_N * 4);
  for (int i = 0; i < T_N; i++)
    w[i] = 0xe1a00000u; /* nop */
  w[T_FN / 4] = PW_PUSH_R4_R11;
  w[T_FN / 4 + 1] = PW_VPUSH_D8_D12;
  w[T_BL / 4] = bl_to(T_BL, T_FN);
  w[T_GOTLDR / 4] = ldr_pc(T_GOTLDR, T_LITGOT, 3);
  w[T_MIDLDR / 4] = ldr_pc(T_MIDLDR, T_LITMID, 1);
  w[T_SLDR / 4] = ldr_pc(T_SLDR, T_LITSTR, 2);
  w[T_ADD / 4] = add_pc(3, 3);
  w[T_LITGOT / 4] = T_GOT - (T_ADD + 8);          /* GOT_org - pc */
  w[T_LITMID / 4] = 0x1234;                        /* unrelated */
  w[T_LITSTR / 4] = (uint32_t)(T_STR - T_GOT);     /* S - GOT (wraps) */
  memcpy((uint8_t *)w + T_STR, PW_NEEDLE, sizeof PW_NEEDLE);
}

static void test_scan(void) {
  static uint32_t w[T_N];
  pw_sites_t s;

  build_image(w);
  check("scan: synthetic StartAndFastForward found",
        pw_scan_text(w, T_N, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s) &&
            s.fn_off == T_FN && s.bl_off == T_BL);

  ((char *)w)[T_STR] ^= 0x01; /* needle corrupted */
  check("scan: corrupted needle rejected",
        !pw_scan_text(w, T_N, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s));
  ((char *)w)[T_STR] ^= 0x01;

  w[T_LITSTR / 4] ^= 0x10; /* wrong GOTOFF delta */
  check("scan: broken GOTOFF literal rejected",
        !pw_scan_text(w, T_N, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s));
  w[T_LITSTR / 4] ^= 0x10;

  w[T_ADD / 4] = 0xe1a00000u; /* drop the GOT materialization */
  check("scan: missing add pc,rX rejected",
        !pw_scan_text(w, T_N, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s));
  w[T_ADD / 4] = add_pc(3, 3);

  w[T_FN / 4 + 1] = 0xe1a00000u; /* drop the vpush */
  check("scan: prologue without vpush rejected",
        !pw_scan_text(w, T_N, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s));
  w[T_FN / 4 + 1] = PW_VPUSH_D8_D12;

  w[T_BL / 4 + 1] = bl_to(T_BL + 4, T_FN); /* second caller */
  check("scan: two call sites rejected",
        !pw_scan_text(w, T_N, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s));
  w[T_BL / 4] = 0xe1a00000u; /* now zero callers */
  w[T_BL / 4 + 1] = 0xe1a00000u;
  check("scan: zero call sites rejected",
        !pw_scan_text(w, T_N, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s));
  w[T_BL / 4] = bl_to(T_BL, T_FN);

  check("scan: tiny buffer rejected",
        !pw_scan_text(w, 8, PW_NEEDLE, sizeof PW_NEEDLE - 1, &s));
}

/* ---------- roData sanity gate ---------- */

static void test_rodata(void) {
  uint8_t ro[0x20];
  memset(ro, 0, sizeof ro);
  float len = 5.0f;
  memcpy(ro, &len, 4);
  ro[PW_RO_LOOPING] = 1;
  ro[PW_RO_PREWARM] = 1;
  check("rodata: valid descriptor accepted", pw_rodata_ok(ro));

  float half = 0.5f, tiny = 0.0005f;
  memcpy(ro, &half, 4);
  check("rodata: sub-second looping duration accepted", pw_rodata_ok(ro));
  memcpy(ro, &tiny, 4);
  check("rodata: sub-milli length still rejected", !pw_rodata_ok(ro));
  memcpy(ro, &len, 4);

  float zero = 0.0f, neg = -1.0f, nan_ = 0.0f / 0.0f, big = 99999.0f;
  memcpy(ro, &zero, 4);
  check("rodata: zero length rejected", !pw_rodata_ok(ro));
  memcpy(ro, &neg, 4);
  check("rodata: negative length rejected", !pw_rodata_ok(ro));
  memcpy(ro, &nan_, 4);
  check("rodata: NaN length rejected", !pw_rodata_ok(ro));
  memcpy(ro, &big, 4);
  check("rodata: absurd length rejected", !pw_rodata_ok(ro));

  memcpy(ro, &len, 4);
  ro[PW_RO_LOOPING] = 2;
  check("rodata: looping byte >1 rejected", !pw_rodata_ok(ro));
  ro[PW_RO_LOOPING] = 1;
  ro[PW_RO_PREWARM] = 7;
  check("rodata: prewarm byte >1 rejected", !pw_rodata_ok(ro));
  ro[PW_RO_PREWARM] = 0;
  check("rodata: prewarm=0 still a valid descriptor", pw_rodata_ok(ro));
  check("rodata: NULL rejected", !pw_rodata_ok(NULL));
  check("rodata: low pointer rejected", !pw_rodata_ok((const uint8_t *)0x100));
}

/* ---------- wrapper contract ----------
 * pw_invoke carries the whole bypass decision; the guest-width pointer
 * read that feeds it is the cc_rptr idiom already proven in
 * collider_cache, so the host test drives pw_invoke directly. The
 * mock original behaves like the real StartAndFastForward: it writes
 * maxLifetime (10.0f) into *out_t BEFORE looking at the prewarm byte. */
static struct {
  void *ps;
  uint32_t dt;
  uint8_t prewarm_seen;
  float life; /* maxLifetime the mock writes into *out_t */
  int calls, ret;
} mock;

static int mock_orig(void *ps, void *out_t, uint32_t dt_bits) {
  mock.ps = ps;
  mock.dt = dt_bits;
  /* ro == ps in these subtests; the NULL-descriptor case passes NULL */
  mock.prewarm_seen = ps ? ((uint8_t *)ps)[PW_RO_PREWARM] : 0xff;
  if (out_t)
    memcpy(out_t, &mock.life, 4);
  mock.calls++;
  return mock.ret; /* test_wrapper keeps it 1 except the r=0 case */
}

static void test_wrapper(void) {
  uint8_t ro[0x20];
  memset(ro, 0, sizeof ro);
  float len = 8.0f;
  memcpy(ro, &len, 4);
  ro[PW_RO_LOOPING] = 1;
  ro[PW_RO_PREWARM] = 1;
  g_hook.orig = mock_orig;
  mock.ret = 1;
  mock.life = 10.0f;
  float out_t = 3.0f;
  uint32_t dt = 0x41f00000u; /* 30.0f bits */
  int skipped = 0, zeroed = 0;
  float orig_out_dt = -7.0f;

  /* THE fix: exact Play()-prewarm signature (skip, prewarm, dt == 0)
   * -> *out_t zeroed even though the original wrote maxLifetime */
  int r = pw_invoke(1, ro, &out_t, 0, ro, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: prewarm dt=0 -> orig sees flag cleared + dt 0",
        r == 1 && mock.calls == 1 && mock.prewarm_seen == 0 &&
            mock.dt == 0 && skipped == 1);
  check("wrapper: *out_t zeroed to 0.0f", out_t == 0.0f && zeroed == 1);
  check("wrapper: telemetry captured orig maxLifetime",
        orig_out_dt == 10.0f);
  check("wrapper: descriptor byte restored after the call",
        ro[PW_RO_PREWARM] == 1);

  /* manual script Simulate(t > 0, true) with a BIG t: 4B zeroes the
   * handed-back duration on the skip arm too -- the experiment must
   * kill every >= PW_BIG_AT request, whatever called it */
  out_t = 3.0f;
  skipped = 1;
  zeroed = 0;
  orig_out_dt = -7.0f;
  pw_invoke(1, ro, &out_t, dt, ro, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: dt != 0 passes dt through but zeroes big *out_t",
        mock.dt == dt && skipped == 0 && zeroed == 1 && out_t == 0.0f &&
            orig_out_dt == 10.0f && ro[PW_RO_PREWARM] == 1);

  /* small manual fast-forward (< PW_BIG_AT): passthrough, *out_t kept */
  mock.life = 2.0f;
  out_t = 3.0f;
  skipped = 1;
  zeroed = 0;
  pw_invoke(1, ro, &out_t, dt, ro, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: small dt != 0 request passes with *out_t kept",
        mock.dt == dt && skipped == 0 && zeroed == 0 && out_t == 2.0f &&
            orig_out_dt == 2.0f);
  mock.life = 10.0f;

  /* diagnostics-only arm (skip off): nothing cleared, nothing zeroed */
  out_t = 3.0f;
  zeroed = 9;
  pw_invoke(0, ro, &out_t, 0, ro, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: skip off -> flag, dt and *out_t untouched",
        mock.dt == 0 && mock.prewarm_seen == 1 && out_t == 10.0f &&
            skipped == 0 && zeroed == 0 && orig_out_dt == 10.0f);

  /* non-prewarm system under skip: a big request is still zeroed (4B) */
  ro[PW_RO_PREWARM] = 0;
  out_t = 3.0f;
  zeroed = 0;
  pw_invoke(1, ro, &out_t, 0, ro, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: non-prewarm big request zeroed on skip arm",
        mock.prewarm_seen == 0 && skipped == 0 && zeroed == 1 &&
            out_t == 0.0f);
  ro[PW_RO_PREWARM] = 1;

  /* NULL descriptor found: passthrough unchanged (bar the 4B zero) */
  out_t = 3.0f;
  zeroed = 0;
  pw_invoke(1, NULL, &out_t, dt, NULL, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: NULL descriptor passes through unchanged",
        mock.dt == dt && mock.prewarm_seen == 0xff && skipped == 0);

  /* degenerate shapes: NULL out_t or original returning 0 must not
   * crash and must not report telemetry that was never read */
  skipped = 1;
  orig_out_dt = -7.0f;
  zeroed = 9;
  pw_invoke(1, ro, NULL, 0, ro, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: NULL out_t still skips, no telemetry",
        skipped == 1 && orig_out_dt == -1.0f && zeroed == 0 &&
            ro[PW_RO_PREWARM] == 1);
  mock.ret = 0;
  out_t = 3.0f;
  skipped = 1;
  orig_out_dt = -7.0f;
  zeroed = 9;
  pw_invoke(1, ro, &out_t, 0, ro, &skipped, &orig_out_dt, &zeroed);
  check("wrapper: orig r=0 keeps *out_t and skips telemetry",
        out_t == 10.0f && skipped == 1 && orig_out_dt == -1.0f &&
            zeroed == 0);
  mock.ret = 1;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  test_scan();
  test_rodata();
  test_wrapper();
  if (failures) {
    fprintf(stderr, "prewarm_guard_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("prewarm_guard_test: all ok\n");
  return 0;
}
