/*
 * collider_cache.c -- persistent PhysX collision-mesh cook cache.
 *
 * Unity 4's CookCollisionMesh runs NxCookConvexMesh / NxCookTriangleMesh
 * on every scene enter; on the reference game that is ~2.0 s of pure
 * cooking per level load (83.5% + 70.4% CPU in the PhysX Cooking SDK
 * across the two hottest seconds of the lvl26 load, re-paid on every
 * reload and reboot). The cooked stream bytes are a pure function of
 * the descriptor, so we cache them:
 *
 *   key   = 128-bit content hash (kind + every scalar desc field +
 *           exact vertex / index / material-index bytes, strided)
 *   value = the byte sequence NxCook* emits into the NxStream
 *
 * Hooking is generic: CookCollisionMesh is located by pattern (the
 * unique `movw r0,#0x126f / movt r0,#0x3a83` pair that loads
 * convexEdgeThreshold = 0.001f, bracketed by two bl's whose targets
 * both validate as cook entry points -- `cmp r3,#2` plus
 * `cmp r3,#65536` in the first 24 instructions). No hardcoded
 * offsets; on any other Unity 4.x build the scan misses and the
 * feature disables itself.
 *
 * The capture/replay trick relies on the verified UnityNxMemoryStream
 * ABI: all five store* vtable slots forward to vtable[13] storeBuffer
 * and never touch another field of `this`, so a tee object whose
 * vtable is a copy with slot 13 replaced captures the exact cooked
 * byte stream while forwarding every write unmodified. On a cache hit
 * the blob is re-emitted through the real stream's storeBuffer. This
 * is softfp-safe by construction: every function involved passes
 * arguments in core registers only.
 *
 * Failure safety: any descriptor that cannot be hashed safely
 * (NULL/stale pointers, degenerate strides, pmap cooking, absurd
 * spans) bypasses the cache and cooks through unchanged; a tee that
 * runs out of memory degrades to a pass-through. A corrupted or
 * truncated disk entry is detected (magic / version / hash / exact
 * length / CRC32) and re-cooked. Disk writes go through
 * `<name>.tmp.<pid>` + rename so power loss can never leave a torn
 * collider file behind.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "collider_cache.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "so_util.h" /* text_base/text_size/data_base/data_size */
#include "u4_config.h"
#include "u4_paths.h"

/* ---------------- tunables ---------------- */

enum {
  CC_L1_SLOTS = 64,
  CC_MAX_COOKED = 64u * 1024u * 1024u, /* cap one captured cook */
  CC_MAX_SPAN = 256u * 1024u * 1024u,  /* sane upper bound on one attribute span */
  CC_REPORT_EVERY = 10,                /* lookups between telemetry lines */
};

/* ---------------- 128-bit content hash ----------------
 * Two independent 64-bit lanes: byte-wise FNV-1a (any alignment, any
 * tail) and an 8-byte-chunk splitmix-style accumulator. Pure C, no
 * tables, deterministic across runs on the same (little-endian) host. */

typedef struct {
  uint64_t a, b, n;
} cc_h128;

static uint64_t cc_mix64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdull;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ull;
  x ^= x >> 33;
  return x;
}

static void cc_h_init(cc_h128 *h) {
  h->a = 0xcbf29ce484222325ull;
  h->b = 0x9e3779b97f4a7c15ull;
  h->n = 0;
}

static void cc_h_bytes(cc_h128 *h, const void *p, size_t n) {
  const uint8_t *b = (const uint8_t *)p;
  h->n += n;
  for (size_t i = 0; i < n; i++)
    h->a = (h->a ^ b[i]) * 0x100000001b3ull;
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t v;
    memcpy(&v, b + i, 8);
    h->b = cc_mix64(h->b ^ v);
  }
  if (n > i) {
    uint64_t v = 0;
    memcpy(&v, b + i, n - i);
    h->b = cc_mix64(h->b ^ (v | ((uint64_t)(n - i) << 56)));
  }
}

static void cc_h_u8(cc_h128 *h, uint32_t v) { cc_h_bytes(h, &v, 1); }

static void cc_h_u32(cc_h128 *h, uint32_t v) { cc_h_bytes(h, &v, 4); }

static void cc_h_fin(const cc_h128 *h, uint8_t out[16]) {
  uint64_t fa = cc_mix64(h->a ^ 0x9e3779b97f4a7c15ull ^ h->n);
  uint64_t fb = cc_mix64(h->b ^ 0xcbf29ce484222325ull ^ (h->n * 0xd6e8feb86659fd93ull));
  memcpy(out, &fa, 8);
  memcpy(out + 8, &fb, 8);
}

/* ---------------- descriptor flattening ----------------
 * Guest 32-bit layouts (verified against the reference libunity):
 *
 *   NxTriangleMeshDesc                  NxConvexMeshDesc
 *     +0x00 numVertices                   +0x00 numVertices
 *     +0x04 numTriangles                  +0x04 numTriangles
 *     +0x08 pointStrideBytes              +0x08 pointStrideBytes
 *     +0x0c triangleStrideBytes           +0x0c triangleStrideBytes
 *     +0x10 points                        +0x10 points
 *     +0x14 triangles                     +0x14 triangles
 *     +0x18 flags                         +0x18 flags
 *     +0x1c materialIndexStride
 *     +0x20 materialIndices
 *     +0x24 heightFieldVerticalAxis
 *     +0x28 heightFieldVerticalExtent  (raw bits)
 *     +0x2c pmap
 *     +0x30 convexEdgeThreshold        (raw bits)
 */

typedef struct {
  uint32_t num_vertices, num_triangles;
  uint32_t point_stride, tri_stride, flags;
  uint32_t material_stride, hf_axis, hf_extent_bits, edge_thresh_bits;
  int has_material;
  const void *points, *triangles, *material_indices;
} cc_mesh_t;

static uint32_t cc_r32(const void *p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}

/* Reads a guest pointer field (4 bytes). On the 32-bit device this is
 * the native width; host tests use it with low-valued synthetic
 * pointers. The value is zero-extended, never sign-mangled. */
static const void *cc_rptr(const void *p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return (const void *)(uintptr_t)v;
}

static void cc_flatten(int convex, const void *desc, cc_mesh_t *m) {
  memset(m, 0, sizeof *m);
  m->num_vertices = cc_r32((const uint8_t *)desc + 0x00);
  m->num_triangles = cc_r32((const uint8_t *)desc + 0x04);
  m->point_stride = cc_r32((const uint8_t *)desc + 0x08);
  m->tri_stride = cc_r32((const uint8_t *)desc + 0x0c);
  m->points = cc_rptr((const uint8_t *)desc + 0x10);
  m->triangles = cc_rptr((const uint8_t *)desc + 0x14);
  m->flags = cc_r32((const uint8_t *)desc + 0x18);
  if (!convex) {
    m->material_stride = cc_r32((const uint8_t *)desc + 0x1c);
    m->material_indices = cc_rptr((const uint8_t *)desc + 0x20);
    m->hf_axis = cc_r32((const uint8_t *)desc + 0x24);
    m->hf_extent_bits = cc_r32((const uint8_t *)desc + 0x28);
    /* +0x2c pmap is only checked for NULL by the caller-side guard */
    m->edge_thresh_bits = cc_r32((const uint8_t *)desc + 0x30);
    m->has_material = m->material_indices != NULL;
  }
}

/* ---------------- descriptor hashing ----------------
 * Returns 0 (bypass the cache, cook through unchanged) when the
 * descriptor cannot be hashed safely. */
static int cc_hash_mesh(int convex, const cc_mesh_t *m, const void *pmap,
                        uint8_t out[16]) {
  if (!m->points || m->num_vertices < 3 || m->point_stride < 12)
    return 0;
  uint32_t elem = (m->flags & 0x2u) ? 6 : 12; /* NX_MF_16_BIT_INDICES */
  if (!convex && !m->triangles)
    return 0;
  if (m->triangles && m->tri_stride < elem)
    return 0;
  if (!convex) {
    if (pmap)
      return 0; /* remapped cooking: never cache */
    if (m->has_material && m->material_stride < 2)
      return 0;
  }
  if ((uint64_t)(m->num_vertices - 1) * m->point_stride + 12 > CC_MAX_SPAN)
    return 0;
  if (m->triangles && m->num_triangles &&
      (uint64_t)(m->num_triangles - 1) * m->tri_stride + elem > CC_MAX_SPAN)
    return 0;
  if (!convex && m->has_material &&
      (uint64_t)m->num_triangles * m->material_stride > CC_MAX_SPAN)
    return 0;

  cc_h128 h;
  cc_h_init(&h);
  cc_h_u8(&h, convex ? 'C' : 'T');
  cc_h_u32(&h, m->num_vertices);
  cc_h_u32(&h, m->num_triangles);
  cc_h_u32(&h, m->point_stride);
  cc_h_u32(&h, m->tri_stride);
  cc_h_u32(&h, m->flags);
  cc_h_u32(&h, m->material_stride);
  cc_h_u32(&h, m->hf_axis);
  cc_h_u32(&h, m->hf_extent_bits);
  cc_h_u32(&h, m->edge_thresh_bits);
  cc_h_u8(&h, m->has_material ? 1 : 0);
  /* exact geometry bytes; padding inside a stride is ignored */
  const uint8_t *pts = (const uint8_t *)m->points;
  for (uint32_t i = 0; i < m->num_vertices; i++)
    cc_h_bytes(&h, pts + (uint64_t)i * m->point_stride, 12);
  if (m->triangles) {
    const uint8_t *tri = (const uint8_t *)m->triangles;
    for (uint32_t i = 0; i < m->num_triangles; i++)
      cc_h_bytes(&h, tri + (uint64_t)i * m->tri_stride, elem);
  }
  if (!convex && m->has_material) {
    const uint8_t *mi = (const uint8_t *)m->material_indices;
    for (uint32_t i = 0; i < m->num_triangles; i++)
      cc_h_bytes(&h, mi + (uint64_t)i * m->material_stride, 2);
  }
  cc_h_fin(&h, out);
  return 1;
}

/* ---------------- NxStream tee ----------------
 * vtable layout (UnityNxMemoryStream, verified): slots 0..12 copied
 * verbatim from the real stream, slot 13 = storeBuffer replaced. All
 * integer-register ABI, so softfp/hardfp is irrelevant here. */

enum { CC_VT_STORE_BUFFER = 13, CC_VT_SLOTS = 14 };

typedef void *(*cc_storebuf_fn)(void *self, const void *buf, uint32_t size);

typedef struct {
  void **vtable; /* must stay at offset 0: guest reads this->[0] */
  void *real_stream;
  cc_storebuf_fn real_store_buf;
  uint8_t *cap;
  size_t len, cap_sz;
  int oom;
  void *vt_storage[CC_VT_SLOTS + 2];
} cc_tee_t;

static void *cc_tee_store_buffer(void *self_, const void *buf, uint32_t sz) {
  cc_tee_t *t = (cc_tee_t *)self_;
  if (!t->oom) {
    if (sz > CC_MAX_COOKED || t->len + sz > CC_MAX_COOKED) {
      t->oom = 1;
    } else if (t->len + sz > t->cap_sz) {
      size_t want = t->cap_sz ? t->cap_sz * 2 : 64 * 1024;
      while (want < t->len + sz)
        want *= 2;
      uint8_t *grown = (uint8_t *)realloc(t->cap, want);
      if (!grown) {
        t->oom = 1; /* capture degrades; the real write below still happens */
      } else {
        t->cap = grown;
        t->cap_sz = want;
      }
    }
    if (!t->oom) {
      memcpy(t->cap + t->len, buf, sz);
      t->len += sz;
    }
  }
  t->real_store_buf(t->real_stream, buf, sz);
  return self_;
}

static int cc_tee_init(cc_tee_t *t, void *real_stream) {
  memset(t, 0, sizeof *t);
  if (!real_stream)
    return 0;
  void **rvt = *(void ***)real_stream;
  if (!rvt || !rvt[CC_VT_STORE_BUFFER])
    return 0;
  memcpy(t->vt_storage, rvt, CC_VT_SLOTS * sizeof(void *));
  t->vt_storage[CC_VT_STORE_BUFFER] = (void *)&cc_tee_store_buffer;
  t->vtable = t->vt_storage;
  t->real_stream = real_stream;
  t->real_store_buf = (cc_storebuf_fn)rvt[CC_VT_STORE_BUFFER];
  return 1;
}

static void cc_tee_free(cc_tee_t *t) { free(t->cap); }

/* Re-emit a captured cook through the real stream's storeBuffer. */
static int cc_replay(void *stream, const uint8_t *data, uint32_t size) {
  void **vt = *(void ***)stream;
  cc_storebuf_fn sb = (cc_storebuf_fn)vt[CC_VT_STORE_BUFFER];
  if (!sb)
    return 0;
  sb(stream, data, size);
  return 1;
}

/* ---------------- L1: RAM LRU ---------------- */

typedef struct {
  int valid;
  uint8_t hash[16];
  uint8_t *data; /* owned */
  size_t size;
  uint64_t stamp;
} cc_l1_slot;

static cc_l1_slot g_l1[CC_L1_SLOTS];
static size_t g_l1_bytes;
static size_t g_l1_budget = 16u * 1024 * 1024;
static uint64_t g_l1_stamp;

static cc_l1_slot *cc_l1_find(const uint8_t hash[16]) {
  for (int i = 0; i < CC_L1_SLOTS; i++)
    if (g_l1[i].valid && memcmp(g_l1[i].hash, hash, 16) == 0)
      return &g_l1[i];
  return NULL;
}

/* Takes ownership of `data` on success (frees it when rejected). */
static void cc_l1_put(const uint8_t hash[16], uint8_t *data, size_t size) {
  if (!data || !size || size > g_l1_budget) {
    free(data);
    return;
  }
  /* two concurrent misses on the same mesh can race past the find in
   * cc_hook_common; only the first miss owns the slot */
  if (cc_l1_find(hash)) {
    free(data);
    return;
  }
  cc_l1_slot *s = NULL;
  for (int i = 0; i < CC_L1_SLOTS; i++)
    if (!g_l1[i].valid) {
      s = &g_l1[i];
      break;
    }
  if (!s) {
    uint64_t oldest = ~0ull;
    for (int i = 0; i < CC_L1_SLOTS; i++)
      if (g_l1[i].stamp <= oldest) {
        oldest = g_l1[i].stamp;
        s = &g_l1[i];
      }
    free(s->data);
    g_l1_bytes -= s->size;
    s->data = NULL;
    s->valid = 0;
  }
  memcpy(s->hash, hash, 16);
  s->data = data;
  s->size = size;
  s->stamp = ++g_l1_stamp;
  s->valid = 1;
  g_l1_bytes += size;
  while (g_l1_bytes > g_l1_budget) {
    cc_l1_slot *victim = NULL;
    uint64_t oldest = ~0ull;
    for (int i = 0; i < CC_L1_SLOTS; i++)
      if (g_l1[i].valid && g_l1[i].stamp <= oldest) {
        oldest = g_l1[i].stamp;
        victim = &g_l1[i];
      }
    if (!victim || victim == s)
      break;
    free(victim->data);
    victim->data = NULL; /* keep evicted slots safe to walk again */
    g_l1_bytes -= victim->size;
    victim->valid = 0;
  }
}

/* ---------------- L2: persistent disk ---------------- */

static char g_dir[512];
static int g_disk_on;

static uint32_t cc_crc32(uint32_t crc, const void *p, size_t n) {
  static uint32_t table[256];
  static int ready;
  if (!ready) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++)
        c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
      table[i] = c;
    }
    ready = 1;
  }
  const uint8_t *b = (const uint8_t *)p;
  crc ^= 0xffffffffu;
  for (size_t i = 0; i < n; i++)
    crc = table[(crc ^ b[i]) & 0xff] ^ (crc >> 8);
  return crc ^ 0xffffffffu;
}

static void cc_hex_name(const uint8_t hash[16], char out[32 + 8]) {
  static const char hex[] = "0123456789abcdef";
  for (int i = 0; i < 16; i++) {
    out[i * 2] = hex[hash[i] >> 4];
    out[i * 2 + 1] = hex[hash[i] & 15];
  }
  memcpy(out + 32, ".u4cc", 6);
}

static void cc_mkdir_p(const char *path) {
  char tmp[512];
  if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp)
    return;
  for (char *p = tmp + 1; *p; p++)
    if (*p == '/') {
      *p = 0;
      mkdir(tmp, 0755);
      *p = '/';
    }
  mkdir(tmp, 0755);
}

/* Header: "U4CC" | u32 version | hash[16] | u32 data_len | u32 crc32. */
enum { CC_HDR = 4 + 4 + 16 + 4 + 4, CC_VERSION = 1 };

static uint8_t *cc_disk_load(const uint8_t hash[16], size_t *out_size) {
  char name[64], path[600];
  cc_hex_name(hash, name);
  if (snprintf(path, sizeof path, "%s/%s", g_dir, name) >= (int)sizeof path)
    return NULL;
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  uint8_t hdr[CC_HDR];
  uint8_t *data = NULL;
  if (fread(hdr, 1, CC_HDR, f) == CC_HDR && memcmp(hdr, "U4CC", 4) == 0 &&
      cc_r32(hdr + 4) == CC_VERSION && memcmp(hdr + 8, hash, 16) == 0) {
    uint32_t len = cc_r32(hdr + 24);
    uint32_t want_crc = cc_r32(hdr + 28);
    struct stat st;
    if (len && len <= CC_MAX_COOKED && fstat(fileno(f), &st) == 0 &&
        st.st_size == (off_t)(CC_HDR + len)) {
      data = (uint8_t *)malloc(len);
      if (data && fread(data, 1, len, f) == len &&
          cc_crc32(0, data, len) == want_crc) {
        fclose(f);
        *out_size = len;
        return data;
      }
      free(data);
      data = NULL;
    }
  }
  fclose(f);
  unlink(path); /* torn / stale / corrupt: never serve, never re-read */
  return NULL;
}

static void cc_disk_save(const uint8_t hash[16], const uint8_t *data,
                         size_t size) {
  static volatile uint32_t seq;
  char name[64], path[600], tmp[648];
  uint32_t my_seq;
  cc_hex_name(hash, name);
  if (snprintf(path, sizeof path, "%s/%s", g_dir, name) >= (int)sizeof path)
    return;
  my_seq = __sync_fetch_and_add(&seq, 1);
  snprintf(tmp, sizeof tmp, "%s.tmp.%ld.%u", path, (long)getpid(), my_seq);
  FILE *f = fopen(tmp, "wb");
  if (!f) {
    cc_mkdir_p(g_dir); /* someone deleted the dir mid-run: retry once */
    f = fopen(tmp, "wb");
    if (!f)
      return;
  }
  uint8_t hdr[CC_HDR];
  memcpy(hdr, "U4CC", 4);
  uint32_t ver = CC_VERSION, len = (uint32_t)size,
           crc = cc_crc32(0, data, size);
  memcpy(hdr + 4, &ver, 4);
  memcpy(hdr + 8, hash, 16);
  memcpy(hdr + 24, &len, 4);
  memcpy(hdr + 28, &crc, 4);
  int ok = fwrite(hdr, 1, CC_HDR, f) == CC_HDR &&
           fwrite(data, 1, size, f) == size;
  ok = (fflush(f) == 0) && ok;
  if (ok)
    fsync(fileno(f));
  if (fclose(f) != 0 || !ok) {
    unlink(tmp);
    return;
  }
  if (rename(tmp, path) != 0)
    unlink(tmp);
}

/* ---------------- pattern scan (host-testable, no globals) ---------------- */

typedef struct {
  uint32_t tri_bl, tri_target, cvx_bl, cvx_target; /* byte offsets */
} cc_sites_t;

#define CC_MOVW_126F 0xe301026fu /* movw r0, #0x126f */
#define CC_MOVT_3A83 0xe3430a83u /* movt r0, #0x3a83 */
#define CC_CMP_R3_2 0xe3530002u  /* cmp r3, #2 */
#define CC_CMP_R3_64K 0xe3530801u /* cmp r3, #65536 */

/* BL target for the word at byte offset `off`, or 0 when not a BL. */
static uint32_t cc_bl_target(const uint32_t *w, size_t n_words, size_t off) {
  uint32_t insn = w[off / 4];
  if ((insn & 0xff000000u) != 0xeb000000u)
    return 0;
  uint32_t imm = insn & 0xffffffu;
  int64_t delta = (imm & 0x800000u) ? (int64_t)imm - 0x1000000 : (int64_t)imm;
  int64_t t = (int64_t)off + 8 + delta * 4;
  if (t < 0 || (uint64_t)t + 96 > (uint64_t)n_words * 4)
    return 0;
  return (uint32_t)t;
}

static int cc_looks_like_cook(const uint32_t *w, size_t n_words, uint32_t t) {
  int has2 = 0, has64 = 0;
  for (int i = 0; i < 24; i++) {
    uint32_t insn = w[t / 4 + i];
    if (insn == CC_CMP_R3_2)
      has2 = 1;
    if (insn == CC_CMP_R3_64K)
      has64 = 1;
  }
  return has2 && has64;
}

/* Full chain: the unique 0.001f materialization, one validated BL
 * within 160 B after it (triangle cook) and one within 240 B before
 * it (convex cook). Returns 1 on exactly this constellation. */
static int cc_scan_text(const uint32_t *w, size_t n_words, cc_sites_t *out) {
  size_t n_bytes = n_words * 4;
  if (n_words < 8)
    return 0;
  for (size_t off = 0; off + 20 <= n_bytes; off += 4) {
    if (w[off / 4] != CC_MOVW_126F)
      continue;
    int movt = 0;
    for (size_t d = 4; d <= 16; d += 4)
      if (off + d + 4 <= n_bytes && w[(off + d) / 4] == CC_MOVT_3A83)
        movt = 1;
    if (!movt)
      continue;
    uint32_t tri_bl = 0, tri_t = 0;
    for (size_t d = 4; d <= 160; d += 4) {
      if (off + d + 4 > n_bytes)
        break;
      uint32_t t = cc_bl_target(w, n_words, off + d);
      if (t && cc_looks_like_cook(w, n_words, t)) {
        tri_bl = (uint32_t)(off + d);
        tri_t = t;
        break;
      }
    }
    if (!tri_bl)
      continue;
    uint32_t cvx_bl = 0, cvx_t = 0;
    for (size_t d = 4; d <= 240; d += 4) {
      if (off < d)
        break;
      uint32_t t = cc_bl_target(w, n_words, off - d);
      if (t && cc_looks_like_cook(w, n_words, t)) {
        cvx_bl = (uint32_t)(off - d);
        cvx_t = t;
        break;
      }
    }
    if (!cvx_bl)
      continue;
    out->tri_bl = tri_bl;
    out->tri_target = tri_t;
    out->cvx_bl = cvx_bl;
    out->cvx_target = cvx_t;
    return 1;
  }
  return 0;
}

/* ---------------- trampoline + patch ---------------- */

typedef int (*cc_cook_fn)(const void *desc, void *stream);

static struct {
  int on;
  cc_cook_fn orig_tri, orig_cvx;
} g_hook;

static int cc_hook_tri(const void *desc, void *stream);
static int cc_hook_cvx(const void *desc, void *stream);

static int cc_in_bl_range(uintptr_t stub, uintptr_t from) {
  int64_t d = (int64_t)(stub - from);
  return d > -0x01e00000ll && d < 0x01e00000ll; /* stay inside ±30 MB */
}

/* Prefer the untouched RWX tail of libunity's 256 MB arena (mapped by
 * load_stage, only the text range was hardened to RX); fall back to a
 * hinted anonymous page.
 * SHARED-PAGE PROTOCOL: this file owns arena offset +0x2000 (bytes
 * 0..32 of that page, two 8-byte stubs). Any future hook must pick the
 * next free 0x1000 slot up (+0x3000 is free again since the prewarm
 * guard was removed) — the arena tail is never grown dynamically. */
static void *cc_alloc_trampoline(uintptr_t bl_a, uintptr_t bl_b) {
  if (data_base && data_size && data_size < (64u << 20)) {
    uintptr_t t = (uintptr_t)data_base + ((data_size + 0xfff) & ~(uintptr_t)0xfff) + 0x2000;
    if (cc_in_bl_range(t, bl_a) && cc_in_bl_range(t, bl_b))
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
    if (cc_in_bl_range((uintptr_t)p, bl_a) && cc_in_bl_range((uintptr_t)p, bl_b))
      return p;
    munmap(p, 0x1000);
  }
  return NULL;
}

/* Redirect the BL at `bl_at` to the 8-byte LDR-PC stub at `stub`.
 * Two-phase on purpose: both call sites are opened (mprotect RWX) and
 * validated before either word is rewritten, so a failure can never
 * leave one of the two cooks hooked with the wrapper state unset. */
static long cc_page_size(void) {
  long ps = sysconf(_SC_PAGESIZE);
  return ps > 0 ? ps : 4096;
}

static int cc_open_bl(uintptr_t bl_at) {
  uintptr_t page = bl_at & ~((uintptr_t)cc_page_size() - 1);
  if (mprotect((void *)page, (size_t)cc_page_size(),
               PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
    return 0;
  if ((*(uint32_t *)bl_at & 0xff000000u) != 0xeb000000u)
    return 0;
  return 1;
}

static int cc_write_bl(uintptr_t bl_at, void *stub) {
  int64_t delta = (int64_t)((uintptr_t)stub - bl_at) - 8;
  if (delta <= -0x01e00000ll || delta >= 0x01e00000ll)
    return 0;
  *(uint32_t *)bl_at = 0xeb000000u | (((uint64_t)delta >> 2) & 0xffffffu);
  return 1;
}

static void cc_close_bl(uintptr_t bl_at) {
  uintptr_t page = bl_at & ~((uintptr_t)cc_page_size() - 1);
  __builtin___clear_cache((char *)bl_at, (char *)bl_at + 4);
  mprotect((void *)page, (size_t)cc_page_size(), PROT_READ | PROT_EXEC);
  __builtin___clear_cache((char *)page, (char *)page + cc_page_size());
}

/* ---------------- runtime state / telemetry ---------------- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
  uint32_t tri_hit, tri_miss, cvx_hit, cvx_miss;
  uint32_t disk_hit, disk_write, bypass;
  uint64_t cook_us, replay_us, bytes_cached;
  uint32_t lookups;
} g_st;

static uint64_t cc_now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000;
}

static void cc_report_locked(void) {
  uint32_t tri_t = g_st.tri_hit + g_st.tri_miss;
  uint32_t cvx_t = g_st.cvx_hit + g_st.cvx_miss;
  uint32_t miss = g_st.tri_miss + g_st.cvx_miss;
  uint32_t hits = g_st.tri_hit + g_st.cvx_hit + g_st.disk_hit;
  uint64_t saved_us = miss ? (g_st.cook_us / miss) * hits : 0;
  fprintf(stderr,
          "[collider-cache] tri=%u/%u cvx=%u/%u disk=%u wr=%u bypass=%u "
          "ram=%zuKB cook_ms=%llu saved_ms~%llu\n",
          g_st.tri_hit, tri_t, g_st.cvx_hit, cvx_t, g_st.disk_hit,
          g_st.disk_write, g_st.bypass, g_l1_bytes / 1024,
          (unsigned long long)(g_st.cook_us / 1000),
          (unsigned long long)(saved_us / 1000));
}

void u4_collider_cache_report(void) {
  pthread_mutex_lock(&g_lock);
  if (g_st.lookups)
    cc_report_locked();
  pthread_mutex_unlock(&g_lock);
}

/* ---------------- the hooks ---------------- */

static int cc_hook_common(int convex, const void *desc, void *stream) {
  cc_cook_fn orig = convex ? g_hook.orig_cvx : g_hook.orig_tri;
  uint8_t hash[16];
  if (!desc || !stream) {
    pthread_mutex_lock(&g_lock);
    g_st.bypass++;
    pthread_mutex_unlock(&g_lock);
    return orig ? orig(desc, stream) : 0;
  }
  cc_mesh_t m;
  cc_flatten(convex, desc, &m);
  const void *pmap = convex ? NULL : cc_rptr((const uint8_t *)desc + 0x2c);
  if (!cc_hash_mesh(convex, &m, pmap, hash)) {
    pthread_mutex_lock(&g_lock);
    g_st.bypass++;
    pthread_mutex_unlock(&g_lock);
    return orig(desc, stream);
  }
  uint64_t t0 = cc_now_us();
  pthread_mutex_lock(&g_lock);
  cc_l1_slot *hit = cc_l1_find(hash);
  if (hit) {
    hit->stamp = ++g_l1_stamp;
    int ok = cc_replay(stream, hit->data, (uint32_t)hit->size);
    if (ok) {
      if (convex)
        g_st.cvx_hit++;
      else
        g_st.tri_hit++;
      g_st.replay_us += cc_now_us() - t0;
      if (++g_st.lookups % CC_REPORT_EVERY == 0)
        cc_report_locked();
    }
    pthread_mutex_unlock(&g_lock);
    if (ok)
      return 1;
    /* stream without a storeBuffer slot: fall through to a real cook */
  } else {
    pthread_mutex_unlock(&g_lock);
  }
  if (g_disk_on) {
    size_t size = 0;
    uint8_t *data = cc_disk_load(hash, &size);
    if (data) {
      int ok = cc_replay(stream, data, (uint32_t)size);
      pthread_mutex_lock(&g_lock);
      cc_l1_put(hash, data, size);
      g_st.disk_hit++;
      g_st.bytes_cached += size;
      if (ok && ++g_st.lookups % CC_REPORT_EVERY == 0)
        cc_report_locked();
      pthread_mutex_unlock(&g_lock);
      if (ok)
        return 1;
      /* a replay failure means an unusable stream: cook for real */
    }
  }
  /* miss: cook through a capturing tee */
  cc_tee_t tee;
  if (cc_tee_init(&tee, stream)) {
    int r = orig(desc, &tee);
    uint64_t us = cc_now_us() - t0;
    pthread_mutex_lock(&g_lock);
    if (convex)
      g_st.cvx_miss++;
    else
      g_st.tri_miss++;
    g_st.cook_us += us;
    if (r && !tee.oom && tee.len) {
      g_st.bytes_cached += tee.len;
      if (g_disk_on) {
        pthread_mutex_unlock(&g_lock);
        cc_disk_save(hash, tee.cap, tee.len);
        pthread_mutex_lock(&g_lock);
        g_st.disk_write++;
      }
      uint8_t *copy = (uint8_t *)malloc(tee.len);
      if (copy) {
        memcpy(copy, tee.cap, tee.len);
        cc_l1_put(hash, copy, tee.len);
      }
    }
    if (++g_st.lookups % CC_REPORT_EVERY == 0)
      cc_report_locked();
    pthread_mutex_unlock(&g_lock);
    cc_tee_free(&tee);
    return r;
  }
  int r = orig(desc, stream);
  pthread_mutex_lock(&g_lock);
  if (convex)
    g_st.cvx_miss++;
  else
    g_st.tri_miss++;
  g_st.cook_us += cc_now_us() - t0;
  pthread_mutex_unlock(&g_lock);
  return r;
}

static int cc_hook_tri(const void *desc, void *stream) {
  return cc_hook_common(0, desc, stream);
}

static int cc_hook_cvx(const void *desc, void *stream) {
  return cc_hook_common(1, desc, stream);
}

/* ---------------- install ---------------- */

int u4_collider_cache_install(void) {
  if (!u4_config_bool("perf", "collider_cache", 1)) {
    fprintf(stderr, "[collider-cache] disabled by config\n");
    return 0;
  }
  /* cc_disk_load / cc_disk_save run outside g_lock, so the lazy table
   * init inside cc_crc32 could race on the first miss from two cook
   * threads — prime it once here, single-threaded install time */
  (void)cc_crc32(0, "", 0);
  long mb = u4_config_int("perf", "collider_cache_mb", 16);
  if (mb < 0)
    mb = 0;
  if (mb > 512)
    mb = 512;
  g_l1_budget = (size_t)mb * 1024 * 1024;
  g_disk_on = u4_config_bool("perf", "collider_cache_disk", 1);

  const char *dir = u4_config_str("perf", "collider_cache_dir", "");
  const char *save = u4_paths_save_dir();
  if (dir && *dir)
    snprintf(g_dir, sizeof g_dir, "%s", dir);
  else if (save && *save)
    snprintf(g_dir, sizeof g_dir, "%s/collider_cache", save);
  else
    snprintf(g_dir, sizeof g_dir, "collider_cache");
  if (g_disk_on)
    cc_mkdir_p(g_dir);

  if (!text_base || !text_size) {
    fprintf(stderr, "[collider-cache] no text segment; disabled\n");
    return 0;
  }
  cc_sites_t s;
  if (!cc_scan_text((const uint32_t *)text_base, text_size / 4, &s)) {
    fprintf(stderr, "[collider-cache] pattern not found; disabled\n");
    return 0;
  }
  uintptr_t bl_tri = (uintptr_t)text_base + s.tri_bl;
  uintptr_t bl_cvx = (uintptr_t)text_base + s.cvx_bl;
  uintptr_t tri_fn = (uintptr_t)text_base + s.tri_target;
  uintptr_t cvx_fn = (uintptr_t)text_base + s.cvx_target;

  void *tramp = cc_alloc_trampoline(bl_tri, bl_cvx);
  if (!tramp) {
    fprintf(stderr, "[collider-cache] trampoline out of range; disabled\n");
    return 0;
  }
  uint32_t *stub_tri = (uint32_t *)tramp;
  uint32_t *stub_cvx = stub_tri + 4;
  stub_tri[0] = 0xe51ff004u; /* LDR PC, [PC, #-4] */
  stub_tri[1] = (uint32_t)(uintptr_t)&cc_hook_tri;
  stub_cvx[0] = 0xe51ff004u;
  stub_cvx[1] = (uint32_t)(uintptr_t)&cc_hook_cvx;
  /* stub_cvx spans bytes 16..24, so 16 would miss it */
  __builtin___clear_cache((char *)tramp, (char *)tramp + 32);

  /* the current BL words re-confirm the scan's targets */
  uint32_t w_tri = *(const uint32_t *)bl_tri;
  uint32_t w_cvx = *(const uint32_t *)bl_cvx;
  if ((w_tri & 0xff000000u) != 0xeb000000u ||
      (w_cvx & 0xff000000u) != 0xeb000000u) {
    fprintf(stderr, "[collider-cache] call sites changed under us; disabled\n");
    return 0;
  }
  g_hook.orig_tri = (cc_cook_fn)tri_fn;
  g_hook.orig_cvx = (cc_cook_fn)cvx_fn;
  /* open both pages before writing either instruction (all-or-nothing) */
  int tri_open = cc_open_bl(bl_tri);
  int cvx_open = tri_open ? cc_open_bl(bl_cvx) : 0;
  if (!tri_open || !cvx_open) {
    fprintf(stderr, "[collider-cache] page open failed; disabled\n");
    if (tri_open)
      cc_close_bl(bl_tri);
    g_hook.orig_tri = g_hook.orig_cvx = NULL;
    return 0;
  }
  if (!cc_write_bl(bl_tri, stub_tri) || !cc_write_bl(bl_cvx, stub_cvx)) {
    fprintf(stderr, "[collider-cache] rewrite failed; disabled\n");
    *(uint32_t *)bl_tri = w_tri; /* restore whatever got rewritten */
    *(uint32_t *)bl_cvx = w_cvx;
    cc_close_bl(bl_tri);
    cc_close_bl(bl_cvx);
    g_hook.orig_tri = g_hook.orig_cvx = NULL;
    return 0;
  }
  cc_close_bl(bl_tri);
  cc_close_bl(bl_cvx);
  g_hook.on = 1;
  fprintf(stderr,
          "[collider-cache] hooked tri=+0x%x cvx=+0x%x tramp=%p mb=%ld "
          "disk=%d dir=%s\n",
          s.tri_bl, s.cvx_bl, tramp, mb, g_disk_on, g_dir);
  return 1;
}
