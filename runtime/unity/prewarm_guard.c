/*
 * prewarm_guard.c -- see prewarm_guard.h.
 *
 * Discovery chain (verified against the reference libunity.so,
 * armeabi-v7a 2021 build; every constant below is a structural
 * property of GCC PIC output, not a build-specific offset):
 *
 *   1. the string "Precision issue while prewarming particle system"
 *      lives in PT_LOAD[0] (the RX segment so_util exposes as
 *      text_base/text_size -- .rodata is inside it on Android
 *      GCC/lld builds of this era);
 *   2. its only reference is the position-independent GOTOFF pair
 *      GCC emits: `ldr rA, [pc, #imm]` loading (string - GOT_org)
 *      next to an `add rG, pc, rG` whose own register was loaded from
 *      a literal holding (GOT_org - pc); (add_pc + 8 + lit_got +
 *      lit_str) mod 2^32 == string offset, entirely static -- no
 *      dynamic relocation rewrites either word;
 *   3. the nearest preceding `push {r4..r11, lr}; vpush {d8..d12}`
 *      pair is the StartAndFastForward prologue (the callee-saved
 *      block matches the widest register footprint in the file --
 *      47 such prologues exist, so this is only the LAST step of a
 *      uniquely-keyed chain, never the first);
 *   4. exactly one `bl` in .text targets that prologue: the call
 *      inside ParticleSystem::Simulate. Anything else (zero or
 *      multiple sites) disables the hook.
 *   Reference-build result: fn=+0x1b0724, bl=+0x1ad478.
 *
 * Bypass semantics (disassembly-verified on the same build):
 *   - roData = *(u8 **)(ps + 0x21c), lengthInSec at +0x00,
 *     looping at +0x10, prewarm at +0x11;
 *   - StartAndFastForward itself is cheap: it computes maxLifetime
 *     and stores it to *out_t (0x1b0800/0x1b0818) BEFORE it ever
 *     tests the prewarm byte (0x1b0824) -- so clearing the byte
 *     alone cannot stop the downstream storm;
 *   - the storm runs in Simulate right after the call returns:
 *     out_dt is loaded (0x1ad488/0x1ad5f4) and handed to Update1
 *     (0x1ae1f4) and Update2 (0x1adf18, fixedTimeStep=1), whose
 *     UpdateModules (0x1b43d0) divides it by fixedDeltaTime (0.02 s,
 *     0x1b4444) and loops over AnimationCurve::Evaluate -- that loop
 *     is the multi-second load spike;
 *   - the wrapper therefore fires only on the exact Play()-prewarm
 *     signature (prewarm == 1 && dt_bits == 0.0f), clears the byte
 *     for the duration of the original call, and when the original
 *     returns 1 with a non-NULL out pointer overwrites *out_t with
 *     0.0f after capturing it for telemetry: Update1 then runs once
 *     with dt=0 (clean state init) and Update2 exits immediately
 *     (accumulatedDt 0 < fixedDeltaTime -- zero iterations). Next
 *     frame Play() starts normal playback. On the skip arm ANY
 *     returned fast-forward >= PW_BIG_AT (5 s) is zeroed as well,
 *     passthrough calls included, and every such request logs a BIG
 *     diagnostic line on both arms; the descriptor length floor is
 *     0.001 s, so sub-second looping systems stay eligible.
 *
 * The descriptor byte is restored before the wrapper returns; only
 * this one call ever reads it mid-flight (UnityMain).
 *
 * The dt argument and *out_t are raw float bits in core registers /
 * memory, so the softfp guest ABI needs no bridging from our hardfp
 * build.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "prewarm_guard.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "so_util.h" /* text_base/text_size/data_base/data_size */
#include "../config/u4_config.h"

/* ---------------- tunables ---------------- */

enum {
  PW_SCAN_INSNS = 16,     /* max ldr->add / def->add distance */
  PW_GOT_WINDOW = 0x40,   /* literal-window radius around the pair */
  PW_PRO_BACK = 0x1000,   /* walk-back bound for the prologue */
  PW_SLOW_LOG_MAX = 12,   /* cap diagnostic lines per run */
  PW_BIG_LOG_MAX = 16,    /* cap BIG (>= PW_BIG_AT) lines per run */
  PW_OUTDT_LOG_AT = 100,  /* ms; log calls whose orig_out_dt exceeds it */
  PW_RO_LEN_MAX = 3600,
};
/* seconds; looping Shuriken systems with duration < 1 s are common, so
 * the sanity floor only has to screen degenerate floats */
#define PW_RO_LEN_MIN 0.001f
/* seconds; requests this big get an unconditional BIG diagnostic line
 * on both arms and, on the skip arm, have *out_t zeroed even when they
 * pass the original through (catches the monsters the exact-signature
 * skip can never see: len gate, prewarm == 0, dt != 0) */
#define PW_BIG_AT 5.0f

/* ---------------- guest layout (verified, see file header) ---------------- */

enum { PW_RODATA_PTR = 0x21c, PW_RO_LOOPING = 0x10, PW_RO_PREWARM = 0x11 };

static float pw_bits_f(uint32_t b) {
  float f;
  memcpy(&f, &b, 4);
  return f;
}

/* Descriptor sanity: the offsets above are build-verified, and this
 * gate makes a mismatched build fail CLOSED (pass through unchanged)
 * instead of writing into a random struct -- lengthInSec must be a
 * finite positive float and the two flag bytes plain 0/1. */
static int pw_rodata_ok(const uint8_t *ro) {
  if (!ro || (uintptr_t)ro < 0x10000)
    return 0;
  uint32_t len_bits;
  memcpy(&len_bits, ro, 4);
  float len = pw_bits_f(len_bits);
  if (!(len >= PW_RO_LEN_MIN && len <= (float)PW_RO_LEN_MAX))
    return 0; /* NaN, <= 0 or absurd */
  if (ro[PW_RO_LOOPING] > 1 || ro[PW_RO_PREWARM] > 1)
    return 0;
  return 1;
}

/* ---------------- pattern scan (host-testable, no globals) ---------------- */

typedef struct {
  uint32_t fn_off; /* StartAndFastForward entry */
  uint32_t bl_off; /* the single call site inside Simulate */
} pw_sites_t;

#define PW_LDR_PC 0x059f0000u /* LDR Rd, [pc, #imm12], U=1, any cond */
#define PW_LDR_PC_MASK 0x0fff0000u
#define PW_ADD_PC 0x008f0000u /* ADD Rd, pc, Rm, no shift */
#define PW_ADD_PC_MASK 0x0fff0fe0u
#define PW_PUSH_R4_R11 0xe92d4ff0u
#define PW_VPUSH_D8_D12 0xed2d8b0au

static int pw_is_ldr_pc(uint32_t i) { return (i & PW_LDR_PC_MASK) == PW_LDR_PC; }
static int pw_is_add_pc(uint32_t i) { return (i & PW_ADD_PC_MASK) == PW_ADD_PC; }

/* portable memmem for the .rodata needle */
static const uint8_t *pw_memmem(const uint8_t *h, size_t hn, const uint8_t *n,
                                size_t nn) {
  if (!nn || hn < nn)
    return NULL;
  for (size_t i = 0; i + nn <= hn; i++)
    if (h[i] == n[0] && memcmp(h + i, n, nn) == 0)
      return h + i;
  return NULL;
}

/* BL target for the word at byte offset `off`, or -1 when not a BL. */
static int64_t pw_bl_target(const uint32_t *w, size_t n_words, uint32_t off) {
  uint32_t insn = w[off / 4];
  if ((insn & 0xff000000u) != 0xeb000000u)
    return -1;
  uint32_t imm = insn & 0xffffffu;
  int64_t delta = (imm & 0x800000u) ? (int64_t)imm - 0x1000000 : (int64_t)imm;
  int64_t t = (int64_t)off + 8 + delta * 4;
  if (t < 0 || (uint64_t)t + 8 > (uint64_t)n_words * 4)
    return -1;
  return t;
}

/* The whole chain: needle -> GOTOFF reference -> prologue -> single
 * BL. Returns 1 only on the exact constellation. */
static int pw_scan_text(const uint32_t *w, size_t n_words, const char *needle,
                        size_t needle_len, pw_sites_t *out) {
  size_t n_bytes = n_words * 4;
  if (n_words < 16 || !needle_len)
    return 0;
  const uint8_t *img = (const uint8_t *)w;
  const uint8_t *str = pw_memmem(img, n_bytes, (const uint8_t *)needle,
                                 needle_len);
  if (!str)
    return 0;
  uint32_t s_off = (uint32_t)(str - img);

  for (size_t off = 0; off + 4 + (size_t)PW_SCAN_INSNS * 4 <= n_bytes;
       off += 4) {
    if (!pw_is_ldr_pc(w[off / 4]))
      continue;
    for (size_t f = off + 4;
         f < off + 4 + (size_t)PW_SCAN_INSNS * 4 && f + 4 <= n_bytes;
         f += 4) {
      uint32_t fi = w[f / 4];
      if (!pw_is_add_pc(fi))
        continue;
      uint32_t rgot = fi & 0xf;
      /* nearest preceding definition of the GOT register */
      for (size_t b = f;; b -= 4) {
        if (b < off || f - b > (size_t)PW_SCAN_INSNS * 4)
          break; /* not defined by a pool load in range: skip this add */
        uint32_t bi = w[b / 4];
        if (pw_is_ldr_pc(bi) && ((bi >> 12) & 0xf) == rgot) {
          size_t lit_b = b + 8 + (bi & 0xfff);
          if (lit_b + 4 <= n_bytes) {
            uint32_t got = (uint32_t)(f + 8) + w[lit_b / 4]; /* mod 2^32 */
            /* any pool-loaded word in the window resolving to the
             * needle through this GOT is the string reference */
            size_t lo = off > (size_t)PW_GOT_WINDOW
                            ? off - (size_t)PW_GOT_WINDOW
                            : 0;
            for (size_t a = lo; a < f + (size_t)PW_GOT_WINDOW &&
                                a + 4 <= n_bytes;
                 a += 4) {
              uint32_t ai = w[a / 4];
              if (!pw_is_ldr_pc(ai))
                continue;
              size_t lit_a = a + 8 + (ai & 0xfff);
              if (lit_a + 4 > n_bytes)
                continue;
              if (got + w[lit_a / 4] == s_off) {
                /* walk back to the nearest wide prologue (vpush word
                 * at p, push word at p-4); bounded, underflow-safe */
                size_t back_max =
                    a - 4 < (size_t)PW_PRO_BACK ? a - 4 : (size_t)PW_PRO_BACK;
                for (size_t d = 4; d <= back_max; d += 4) {
                  size_t p = a - d;
                  if (w[p / 4 - 1] == PW_PUSH_R4_R11 &&
                      w[p / 4] == PW_VPUSH_D8_D12) {
                    uint32_t fn = (uint32_t)(p - 4);
                    int64_t bl = -1;
                    int n_bl = 0;
                    for (size_t c = 0; c + 4 <= n_bytes; c += 4) {
                      int64_t t = pw_bl_target(w, n_words, (uint32_t)c);
                      if (t == (int64_t)fn) {
                        n_bl++;
                        bl = (int64_t)c;
                      }
                    }
                    if (n_bl == 1) {
                      out->fn_off = fn;
                      out->bl_off = (uint32_t)bl;
                      return 1;
                    }
                    return 0; /* right function, wrong call topology */
                  }
                }
              }
            }
          }
          break; /* register defined here; inner window already checked */
        }
      }
    }
  }
  return 0;
}

/* ---------------- trampoline + patch (same protocol as collider_cache) ---------------- */

typedef int (*pw_ff_fn)(void *ps, void *out_t, uint32_t dt_bits);

static struct {
  int on;
  int skip;
  pw_ff_fn orig;
} g_hook;

static int pw_in_bl_range(uintptr_t stub, uintptr_t from) {
  int64_t d = (int64_t)(stub - from);
  return d > -0x01e00000ll && d < 0x01e00000ll; /* stay inside ±30 MB */
}

/* Arena tail page +0x3000 (collider_cache owns +0x2000; see the
 * shared-page protocol note there), falling back to an anonymous
 * mapping near the text. */
static void *pw_alloc_trampoline(uintptr_t bl_a) {
  if (data_base && data_size && data_size < (64u << 20)) {
    uintptr_t t = (uintptr_t)data_base + ((data_size + 0xfff) & ~(uintptr_t)0xfff) + 0x3000;
    if (pw_in_bl_range(t, bl_a))
      return (void *)t;
  }
  static const int32_t bias[8] = {1, -1, 2, -2, 4, -4, 8, -8};
  for (int i = 0; i < 32; i++) {
    uintptr_t hint =
        (uintptr_t)text_base + (uintptr_t)bias[i % 8] * (1u << 20) + (uintptr_t)(i / 8) * (1u << 18);
    hint &= ~(uintptr_t)0xfff;
    if (hint < 0x10000)
      continue;
    void *p = mmap((void *)hint, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
      continue;
    if (pw_in_bl_range((uintptr_t)p, bl_a))
      return p;
    munmap(p, 0x1000);
  }
  return NULL;
}

static long pw_page_size(void) {
  long ps = sysconf(_SC_PAGESIZE);
  return ps > 0 ? ps : 4096;
}

static int pw_open_bl(uintptr_t bl_at) {
  uintptr_t page = bl_at & ~((uintptr_t)pw_page_size() - 1);
  if (mprotect((void *)page, (size_t)pw_page_size(),
               PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
    return 0;
  if ((*(uint32_t *)bl_at & 0xff000000u) != 0xeb000000u)
    return 0;
  return 1;
}

static int pw_write_bl(uintptr_t bl_at, void *stub) {
  int64_t delta = (int64_t)((uintptr_t)stub - bl_at) - 8;
  if (delta <= -0x01e00000ll || delta >= 0x01e00000ll)
    return 0;
  *(uint32_t *)bl_at = 0xeb000000u | (((uint64_t)delta >> 2) & 0xffffffu);
  return 1;
}

static void pw_close_bl(uintptr_t bl_at) {
  uintptr_t page = bl_at & ~((uintptr_t)pw_page_size() - 1);
  __builtin___clear_cache((char *)bl_at, (char *)bl_at + 4);
  mprotect((void *)page, (size_t)pw_page_size(), PROT_READ | PROT_EXEC);
  __builtin___clear_cache((char *)page, (char *)page + pw_page_size());
}

/* ---------------- runtime state / telemetry ---------------- */

static struct {
  uint32_t calls, skipped, diag, big;
  uint64_t total_us, skipped_us;
  /* fast-forward seconds that actually reached Simulate's module
   * loop: the requested value when we passed it through, 0 when the
   * wrapper zeroed *out_t -- so an A/B shows 270 s vs 0 s */
  float out_dt_max, out_dt_sum;
  uint32_t out_dt_calls, out_dt_zeroed;
} g_st;

static uint64_t pw_now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000;
}

/* ---------------- the hook ----------------
 * softfp-safe by construction: every argument and the return value
 * travel in core registers (the float is raw bits in r2).
 *
 * Fires only on the exact Play()-automatic-prewarm signature:
 * skip && descriptor says prewarm && dt_bits == 0.0f. Manual script
 * Simulate(t > 0, true) has dt_bits != 0 and passes through.
 * On a skip, the original's *out_t (maxLifetime it computed before
 * its prewarm test) is captured for telemetry and then OVERWRITTEN
 * with 0.0f: Simulate's post-call Update1/Update2 storm sees dt=0,
 * initializes cleanly and iterates zero times.
 * 4B extension: on the skip arm ANY returned request >= PW_BIG_AT
 * (5 s) is zeroed too, passthrough calls included, so the A/B
 * measures the load with ALL fast-forward time removed; every such
 * request leaves a BIG diagnostic line on both arms either way. */
static int pw_invoke(int skip, void *ps, void *out_t, uint32_t dt_bits,
                     uint8_t *ro, int *did_skip, float *orig_out_dt,
                     int *zeroed) {
  *did_skip = 0;
  *orig_out_dt = -1.0f;
  *zeroed = 0;
  if (skip && ro && ro[PW_RO_PREWARM] == 1 && dt_bits == 0) {
    ro[PW_RO_PREWARM] = 0; /* visible only to this one call */
    int r = g_hook.orig(ps, out_t, 0);
    ro[PW_RO_PREWARM] = 1;
    *did_skip = 1;
    if (r == 1 && out_t) {
      memcpy(orig_out_dt, out_t, 4);
      memset(out_t, 0, 4); /* kill the fast-forward Simulate would run */
      *zeroed = 1;
    }
    return r;
  }
  int r = g_hook.orig(ps, out_t, dt_bits);
  if (r == 1 && out_t) {
    memcpy(orig_out_dt, out_t, 4);
    if (skip && *orig_out_dt >= PW_BIG_AT) {
      memset(out_t, 0, 4); /* neutralize the big passthroughs too */
      *zeroed = 1;
    }
  }
  return r;
}

static int pw_hook(void *ps, void *out_t, uint32_t dt_bits) {
  uint64_t t0 = pw_now_us();
  uint8_t *ro = NULL;
  uint32_t len_bits = 0;
  uint8_t looping = 0, prewarm = 0;
  int ro_ok = 0;
  if (ps) {
    memcpy(&ro, (char *)ps + PW_RODATA_PTR, 4); /* guest-width pointer */
    if ((uintptr_t)ro >= 0x10000) {
      /* capture the raw fields even when the gate rejects the
       * descriptor: the BIG line then shows WHY it was rejected */
      memcpy(&len_bits, ro, 4);
      looping = ro[PW_RO_LOOPING];
      prewarm = ro[PW_RO_PREWARM];
      ro_ok = pw_rodata_ok(ro);
    }
  }
  if (!ro_ok)
    ro = NULL; /* offsets do not describe a descriptor here */
  int did_skip = 0, zeroed = 0;
  float orig_out_dt = -1.0f;
  int r = pw_invoke(g_hook.skip, ps, out_t, dt_bits, ro, &did_skip,
                    &orig_out_dt, &zeroed);
  uint64_t us = pw_now_us() - t0;
  g_st.calls++;
  g_st.total_us += us;
  if (did_skip) {
    g_st.skipped++;
    g_st.skipped_us += us;
  }
  /* out_dt telemetry on BOTH arms, counted post-intervention: the
   * skip arm shows what actually reached Simulate's module loop */
  if (orig_out_dt >= 0.0f) {
    float eff = zeroed ? 0.0f : orig_out_dt;
    g_st.out_dt_calls++;
    g_st.out_dt_sum += eff;
    if (eff > g_st.out_dt_max)
      g_st.out_dt_max = eff;
    if (zeroed)
      g_st.out_dt_zeroed++;
    /* unconditional: the whole point is to see the requests the
     * exact-signature skip can never intercept */
    if (orig_out_dt >= PW_BIG_AT && g_st.big < PW_BIG_LOG_MAX) {
      g_st.big++;
      fprintf(stderr,
              "[prewarm-guard] BIG ps=%p dt=%.3f out_dt=%.2fs ro_ok=%d "
              "len=%.3f loop=%d pre=%d%s\n",
              ps, (double)pw_bits_f(dt_bits), (double)orig_out_dt, ro_ok,
              (double)pw_bits_f(len_bits), looping, prewarm,
              did_skip ? " SKIPPED" : (zeroed ? " ZEROED" : ""));
    }
    if (prewarm == 1 && dt_bits == 0 &&
        orig_out_dt > (float)PW_OUTDT_LOG_AT / 1000.0f &&
        g_st.diag < PW_SLOW_LOG_MAX) {
      g_st.diag++;
      fprintf(stderr,
              "[prewarm-guard] ps=%p orig_out_dt=%.2fs len=%.2fs loop=%d "
              "pre=%d%s\n",
              ps, (double)orig_out_dt, (double)pw_bits_f(len_bits), looping,
              prewarm, did_skip ? " SKIPPED" : "");
    }
  }
  return r;
}

/* ---------------- install ---------------- */

static const char PW_NEEDLE[] =
    "Precision issue while prewarming particle system";

int u4_prewarm_guard_install(void) {
  if (!text_base || !text_size) {
    fprintf(stderr, "[prewarm-guard] no text segment; disabled\n");
    return 0;
  }
  g_hook.skip = u4_config_bool("particles", "skip_prewarm", 0);

  pw_sites_t s;
  if (!pw_scan_text((const uint32_t *)text_base, text_size / 4, PW_NEEDLE,
                    sizeof PW_NEEDLE - 1, &s)) {
    fprintf(stderr, "[prewarm-guard] pattern not found; disabled\n");
    return 0;
  }
  uintptr_t bl_at = (uintptr_t)text_base + s.bl_off;
  uintptr_t fn = (uintptr_t)text_base + s.fn_off;

  void *tramp = pw_alloc_trampoline(bl_at);
  if (!tramp) {
    fprintf(stderr, "[prewarm-guard] trampoline out of range; disabled\n");
    return 0;
  }
  uint32_t *stub = (uint32_t *)tramp;
  stub[0] = 0xe51ff004u; /* LDR PC, [PC, #-4] */
  stub[1] = (uint32_t)(uintptr_t)&pw_hook;
  __builtin___clear_cache((char *)tramp, (char *)tramp + 8);

  uint32_t w_orig = *(const uint32_t *)bl_at; /* re-confirm the scan */
  if ((w_orig & 0xff000000u) != 0xeb000000u ||
      pw_bl_target((const uint32_t *)text_base, text_size / 4, s.bl_off) !=
          (int64_t)s.fn_off) {
    fprintf(stderr, "[prewarm-guard] call site changed under us; disabled\n");
    return 0;
  }
  g_hook.orig = (pw_ff_fn)fn;
  if (!pw_open_bl(bl_at)) {
    fprintf(stderr, "[prewarm-guard] page open failed; disabled\n");
    g_hook.orig = NULL;
    return 0;
  }
  if (!pw_write_bl(bl_at, stub)) {
    fprintf(stderr, "[prewarm-guard] rewrite failed; disabled\n");
    *(uint32_t *)bl_at = w_orig;
    pw_close_bl(bl_at);
    g_hook.orig = NULL;
    return 0;
  }
  pw_close_bl(bl_at);
  g_hook.on = 1;
  fprintf(stderr,
          "[prewarm-guard] hooked fn=+0x%x bl=+0x%x tramp=%p skip=%d\n",
          s.fn_off, s.bl_off, tramp, g_hook.skip);
  return 1;
}

void u4_prewarm_guard_report(void) {
  if (!g_hook.on || !g_st.calls)
    return;
  fprintf(stderr,
          "[prewarm-guard] calls=%u skipped=%u diag_logged=%u big=%u "
          "total_ms=%llu skipped_ms=%llu out_dt_calls=%u zeroed=%u "
          "out_dt_max=%.2fs out_dt_sum=%.2fs\n",
          g_st.calls, g_st.skipped, g_st.diag, g_st.big,
          (unsigned long long)(g_st.total_us / 1000),
          (unsigned long long)(g_st.skipped_us / 1000), g_st.out_dt_calls,
          g_st.out_dt_zeroed, (double)g_st.out_dt_max,
          (double)g_st.out_dt_sum);
}
