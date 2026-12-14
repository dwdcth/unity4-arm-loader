/*
 * collider_cache_test.c -- host tests for the PhysX cook cache
 * (hash determinism/sensitivity, NxStream tee round-trip, L1 LRU
 * budget, L2 disk round-trip + corruption rejection, and the ARM
 * pattern matcher against synthetic instruction buffers).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "collider_cache.h"

/* so_util globals the implementation references; stubbed for host. */
void *text_base, *data_base;
size_t text_size, data_size;

#include "collider_cache.c"

static int failures;

static void check(const char *what, int ok) {
  printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok)
    failures++;
}

/* ---------- helpers ---------- */

static cc_mesh_t tri_mesh(uint32_t nv, uint32_t nt, uint32_t pstride,
                          uint32_t tstride, uint32_t flags) {
  cc_mesh_t m;
  memset(&m, 0, sizeof m);
  m.num_vertices = nv;
  m.num_triangles = nt;
  m.point_stride = pstride;
  m.tri_stride = tstride;
  m.flags = flags;
  return m;
}

static void test_hash(void) {
  enum { NV = 5, NT = 3, PSTRIDE = 16, TSTRIDE = 8 };
  static uint8_t verts[NV * PSTRIDE], tris[NT * TSTRIDE];
  for (size_t i = 0; i < sizeof verts; i++)
    verts[i] = (uint8_t)(i * 7 + 1);
  for (size_t i = 0; i < sizeof tris; i++)
    tris[i] = (uint8_t)(i * 13 + 2);

  cc_mesh_t m = tri_mesh(NV, NT, PSTRIDE, TSTRIDE, 2 /* 16-bit */);
  m.points = verts;
  m.triangles = tris;
  uint8_t h0[16], h1[16];
  check("hash: deterministic", cc_hash_mesh(0, &m, NULL, h0) &&
                                 cc_hash_mesh(0, &m, NULL, h1) &&
                                 memcmp(h0, h1, 16) == 0);

  verts[3 * PSTRIDE + 4] ^= 0x40; /* one vertex float byte */
  check("hash: vertex byte flips it",
        cc_hash_mesh(0, &m, NULL, h1) && memcmp(h0, h1, 16) != 0);
  verts[3 * PSTRIDE + 4] ^= 0x40;
  tris[2 * TSTRIDE + 1] ^= 1; /* one triangle index byte */
  check("hash: index byte flips it",
        cc_hash_mesh(0, &m, NULL, h1) && memcmp(h0, h1, 16) != 0);
  tris[2 * TSTRIDE + 1] ^= 1;
  verts[2 * PSTRIDE + 13] ^= 0xff; /* stride padding byte (beyond 12) */
  check("hash: vertex stride padding ignored",
        cc_hash_mesh(0, &m, NULL, h1) && memcmp(h0, h1, 16) == 0);
  verts[2 * PSTRIDE + 13] ^= 0xff;

  cc_mesh_t v = m;
  v.flags = 2 | 4; /* keep 16-bit elem size, flip an unrelated flag bit */
  check("hash: flags flip changes it",
        cc_hash_mesh(0, &v, NULL, h1) && memcmp(h0, h1, 16) != 0);

  v = m;
  v.point_stride = 12;
  check("hash: stride change changes it",
        cc_hash_mesh(0, &v, NULL, h1) && memcmp(h0, h1, 16) != 0);

  v = tri_mesh(NV, NT, PSTRIDE, TSTRIDE, 2);
  v.points = verts;
  v.triangles = tris;
  check("hash: kind byte separates convex",
        cc_hash_mesh(1, &v, NULL, h1) && memcmp(h0, h1, 16) != 0);

  v = m;
  v.hf_extent_bits = 0x3f800000;
  check("hash: triangle-only scalar changes it",
        cc_hash_mesh(0, &v, NULL, h1) && memcmp(h0, h1, 16) != 0);

  /* bypass guards */
  v = tri_mesh(2, NT, 12, 6, 2);
  v.points = verts;
  v.triangles = tris;
  check("hash: <3 vertices bypasses", !cc_hash_mesh(0, &v, NULL, h1));
  v = tri_mesh(NV, NT, 8, 6, 2);
  v.points = verts;
  v.triangles = tris;
  check("hash: point stride <12 bypasses", !cc_hash_mesh(0, &v, NULL, h1));
  v = tri_mesh(NV, NT, 12, 4, 2); /* tri stride < 6 */
  v.points = verts;
  v.triangles = tris;
  check("hash: tri stride < elem bypasses", !cc_hash_mesh(0, &v, NULL, h1));
  v = tri_mesh(NV, NT, 12, 6, 2);
  v.points = verts;
  v.triangles = NULL;
  check("hash: NULL triangles bypasses (tri)", !cc_hash_mesh(0, &v, NULL, h1));
  check("hash: NULL triangles ok (convex)",
        cc_hash_mesh(1, &v, NULL, h1) == 1);
  check("hash: pmap bypasses (tri)", !cc_hash_mesh(0, &m, (const void *)1, h1));
  v = m;
  v.num_vertices = 0xffffffffu;
  check("hash: absurd span bypasses", !cc_hash_mesh(0, &v, NULL, h1));
}

static void test_flatten(void) {
  uint8_t desc[0x34];
  memset(desc, 0, sizeof desc);
  uint32_t u32s[] = {7, 4, 12, 6};
  memcpy(desc + 0x00, &u32s[0], 4);
  memcpy(desc + 0x04, &u32s[1], 4);
  memcpy(desc + 0x08, &u32s[2], 4);
  memcpy(desc + 0x0c, &u32s[3], 4);
  uint32_t ptr = 0x12345678;
  memcpy(desc + 0x10, &ptr, 4);
  memcpy(desc + 0x14, &ptr, 4);
  uint32_t flags = 2, mstride = 8, axis = 1;
  memcpy(desc + 0x18, &flags, 4);
  memcpy(desc + 0x1c, &mstride, 4);
  memcpy(desc + 0x24, &axis, 4);
  uint32_t ext = 0x3f800000, thr = 0x3a83126f;
  memcpy(desc + 0x28, &ext, 4);
  memcpy(desc + 0x30, &thr, 4);
  cc_mesh_t m;
  cc_flatten(0, desc, &m);
  check("flatten: triangle scalars",
        m.num_vertices == 7 && m.num_triangles == 4 && m.point_stride == 12 &&
        m.tri_stride == 6 && m.flags == 2 && m.material_stride == 8 &&
        m.hf_axis == 1 && m.hf_extent_bits == 0x3f800000 &&
        m.edge_thresh_bits == 0x3a83126f);
  check("flatten: guest pointers zero-extended",
        (uintptr_t)m.points == 0x12345678 && m.triangles == m.points);
  uint32_t pmap = 0x2000;
  memcpy(desc + 0x2c, &pmap, 4);
  check("flatten: pmap slot read",
        (uintptr_t)cc_rptr(desc + 0x2c) == 0x2000);
  cc_mesh_t c;
  cc_flatten(1, desc, &c);
  check("flatten: convex stops at 0x18",
        c.num_vertices == 7 && c.material_stride == 0 && !c.has_material);
}

/* ---------- tee ---------- */

typedef struct {
  void **vt;
  uint8_t buf[64 * 1024];
  size_t len;
} mock_stream;

/* mirrors UnityNxMemoryStream: every store* forwards to vtable[13] */
static void *mock_store_buffer(void *self, const void *b, uint32_t sz) {
  mock_stream *s = self;
  memcpy(s->buf + s->len, b, sz);
  s->len += sz;
  return self;
}

static void *mock_store_dword(void *self, uint32_t v) {
  void **vt = *(void ***)self;
  cc_storebuf_fn sb = (cc_storebuf_fn)vt[CC_VT_STORE_BUFFER];
  return sb(self, &v, 4);
}

static void *mock_store_byte(void *self, uint8_t v) {
  void **vt = *(void ***)self;
  cc_storebuf_fn sb = (cc_storebuf_fn)vt[CC_VT_STORE_BUFFER];
  return sb(self, &v, 1);
}

static void test_tee(void) {
  static void *vt[CC_VT_SLOTS];
  for (int i = 0; i < CC_VT_SLOTS; i++)
    vt[i] = (void *)&mock_store_buffer;
  vt[8] = (void *)&mock_store_byte;
  vt[10] = (void *)&mock_store_dword;
  mock_stream real;
  memset(&real, 0, sizeof real);
  real.vt = vt;

  cc_tee_t tee;
  check("tee: init", cc_tee_init(&tee, &real));
  check("tee: vtable copy keeps slots, swaps storeBuffer",
        tee.vt_storage[8] == (void *)&mock_store_byte &&
        tee.vt_storage[10] == (void *)&mock_store_dword &&
        tee.vt_storage[13] == (void *)&cc_tee_store_buffer &&
        tee.real_store_buf == (cc_storebuf_fn)&mock_store_buffer);

  /* cook "through" the tee exactly the way PhysX would: mixed store*
   * calls dispatched via the tee's (copied) vtable slots. */
  mock_store_byte(&tee, 0xde);
  mock_store_byte(&tee, 0xad);
  mock_store_dword(&tee, 0xfeedface);
  cc_storebuf_fn via_vt = (cc_storebuf_fn)tee.vt_storage[CC_VT_STORE_BUFFER];
  via_vt(&tee, "HELLO-COOK", 10);
  check("tee: capture matches forwarded stream",
        tee.len == real.len && memcmp(tee.cap, real.buf, tee.len) == 0 &&
        tee.len == 16 && tee.cap[0] == 0xde && tee.cap[2] == 0xce);

  mock_stream fresh;
  memset(&fresh, 0, sizeof fresh);
  fresh.vt = vt;
  check("tee: replay reproduces the bytes",
        cc_replay(&fresh, tee.cap, (uint32_t)tee.len) && fresh.len == tee.len &&
        memcmp(fresh.buf, tee.cap, fresh.len) == 0);
  cc_tee_free(&tee);
}

/* ---------- L1 ---------- */

static void l1_reset(void) {
  for (int i = 0; i < CC_L1_SLOTS; i++) {
    free(g_l1[i].data);
    memset(&g_l1[i], 0, sizeof g_l1[i]);
  }
  g_l1_bytes = 0;
  g_l1_stamp = 0;
}

static void test_l1(void) {
  l1_reset();
  g_l1_budget = 1024;
  uint8_t hA[16], hB[16], hC[16];
  memset(hA, 0x11, 16);
  memset(hB, 0x22, 16);
  memset(hC, 0x33, 16);
  uint8_t *a = malloc(400), *b = malloc(400), *c = malloc(400);
  memset(a, 0xa5, 400);
  memset(b, 0x5a, 400);
  memset(c, 0xc3, 400);
  cc_l1_put(hB, b, 400); /* older */
  cc_l1_put(hA, a, 400);
  check("l1: both under budget", cc_l1_find(hA) && cc_l1_find(hB) &&
                                   g_l1_bytes == 800);
  cc_l1_put(hC, c, 400); /* 1200 > 1024 -> evict the LRU entry (B) */
  check("l1: budget evicts the LRU entry",
        cc_l1_find(hA) && !cc_l1_find(hB) && cc_l1_find(hC) &&
        g_l1_bytes == 800);
  uint8_t *big = malloc(2048);
  cc_l1_put(hB, big, 2048);
  check("l1: oversize entry rejected", !cc_l1_find(hB) && g_l1_bytes == 800);
  uint8_t *dup = malloc(400);
  memset(dup, 0x5a, 400);
  cc_l1_put(hA, dup, 400); /* duplicate hash: second copy rejected */
  cc_l1_slot *a_slot = cc_l1_find(hA);
  check("l1: duplicate hash does not double-insert",
        a_slot && a_slot->size == 400 && a_slot->data[0] == 0xa5 &&
        g_l1_bytes == 800);
  l1_reset();
  g_l1_budget = 16u * 1024 * 1024;
}

/* ---------- L2 ---------- */

static void test_disk(void) {
  char tmpl[] = "/tmp/u4cc_test_dir.XXXXXX";
  char *dir = mkdtemp(tmpl);
  check("disk: mkdtemp", dir != NULL);
  if (!dir)
    return;
  snprintf(g_dir, sizeof g_dir, "%s", dir);
  g_disk_on = 1;

  uint8_t hash[16], other[16];
  memset(hash, 0x77, 16);
  memset(other, 0x99, 16);
  uint8_t blob[70000]; /* > 64 KiB so the tee growth path doubles twice */
  for (size_t i = 0; i < sizeof blob; i++)
    blob[i] = (uint8_t)(i * 31 + 7);
  cc_disk_save(hash, blob, sizeof blob);

  size_t sz = 0;
  uint8_t *back = cc_disk_load(hash, &sz);
  check("disk: round-trip", back && sz == sizeof blob &&
                                memcmp(back, blob, sizeof blob) == 0);
  free(back);

  check("disk: unknown hash misses", cc_disk_load(other, &sz) == NULL);

  /* corrupt one payload byte -> CRC rejection + unlink */
  char name[64], path[1024];
  cc_hex_name(hash, name);
  snprintf(path, sizeof path, "%s/%s", g_dir, name);
  FILE *f = fopen(path, "r+b");
  check("disk: entry exists on disk", f != NULL);
  if (f) {
    fseek(f, CC_HDR + 12345, SEEK_SET);
    int c = fgetc(f);
    fseek(f, -1, SEEK_CUR);
    fputc(c ^ 0xff, f);
    fclose(f);
    check("disk: CRC rejects corruption", cc_disk_load(hash, &sz) == NULL);
    check("disk: corrupt entry unlinked", access(path, F_OK) != 0);
  }
  /* truncated header -> rejected silently */
  cc_disk_save(hash, blob, sizeof blob);
  truncate(path, 10);
  check("disk: truncation rejected", cc_disk_load(hash, &sz) == NULL);

  char cmd[1200];
  snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
  if (system(cmd) != 0)
    fprintf(stderr, "collider_cache_test: cleanup failed for %s\n", dir);
}

/* ---------- pattern matcher ---------- */

static uint32_t bl_to(uint32_t from_off, uint32_t to_off) {
  int64_t d = (int64_t)to_off - from_off - 8;
  return 0xeb000000u | (uint32_t)((d >> 2) & 0xffffffu);
}

static void put_cook_body(uint32_t *w, uint32_t t) {
  w[t / 4 + 0] = 0xe92d41f0u; /* push */
  w[t / 4 + 8] = CC_CMP_R3_2;
  w[t / 4 + 13] = CC_CMP_R3_64K;
}

static void test_scan(void) {
  enum { N = 0x400 };
  static uint32_t w[N];
  memset(w, 0, sizeof w);
  for (int i = 0; i < N; i++)
    w[i] = 0xe1a00000u; /* nop */

  const uint32_t cvx_t = 0x100, tri_t = 0x200, movw = 0x280;
  put_cook_body(w, cvx_t);
  put_cook_body(w, tri_t);
  w[movw / 4] = CC_MOVW_126F;
  w[movw / 4 + 1] = CC_MOVT_3A83;
  w[(movw - 0x2c) / 4] = bl_to(movw - 0x2c, cvx_t); /* convex: backward */
  w[(movw + 0x64) / 4] = bl_to(movw + 0x64, tri_t); /* triangle: forward */

  cc_sites_t s;
  check("scan: synthetic CookCollisionMesh found",
        cc_scan_text(w, N, &s) && s.tri_bl == movw + 0x64 &&
        s.tri_target == tri_t && s.cvx_bl == movw - 0x2c &&
        s.cvx_target == cvx_t);

  w[movw / 4 + 1] = 0xe1a00000u; /* drop the movt */
  check("scan: missing movt rejected", !cc_scan_text(w, N, &s));
  w[movw / 4 + 1] = CC_MOVT_3A83;

  w[tri_t / 4 + 13] = 0xe1a00000u; /* drop cmp #65536 from the tri target */
  check("scan: unvalidated cook prologue rejected",
        !cc_scan_text(w, N, &s));
  w[tri_t / 4 + 13] = CC_CMP_R3_64K;

  w[(movw + 0x64) / 4] = 0xe1a00000u; /* unlink the triangle bl */
  check("scan: missing triangle bl rejected", !cc_scan_text(w, N, &s));
  w[(movw + 0x64) / 4] = bl_to(movw + 0x64, tri_t);

  check("scan: empty buffer rejected", !cc_scan_text(w, 2, &s));
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  test_hash();
  test_flatten();
  test_tee();
  test_l1();
  test_disk();
  test_scan();
  if (failures) {
    fprintf(stderr, "collider_cache_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("collider_cache_test: all ok\n");
  return 0;
}
